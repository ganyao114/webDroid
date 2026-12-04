#!/usr/bin/env python3
"""Build the upstream Android 17 framework and service DEX files."""

import argparse
import base64
from collections import defaultdict
import gzip
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from urllib.request import urlopen
import zipfile

sys.dont_write_bytecode = True
from build_pm_dex import dex_profile, run, sdk_declarations, write_depfile, write_jar


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
PROFILE = REPO / "patches/aosp17/frameworks_base"
COMPATIBILITY = HERE / "framework_build"
JAVA_BASE = Path("libcore/ojluni/src/main/java")
LIBCORE_LUNI = Path("libcore/luni/src/main/java")
LIBCORE_JSON = Path("libcore/json/src/main/java")
LIBCORE_DALVIK = Path("libcore/dalvik/src/main/java")
LIBCORE_XML = Path("libcore/xml/src/main/java")
JAVA_BASE_ADAPTERS = {
    Path("java/util/Collections.java"): Path("java/util/EmbeddedSynchronizedCollections.java"),
}
THREAD_SOURCE = (JAVA_BASE / "java/lang/Thread.java").as_posix()
CHARACTER_SOURCE = (JAVA_BASE / "java/lang/Character.java").as_posix()
BOOT_FRAGMENTS = {
    THREAD_SOURCE: ("java.lang.Thread", ("State",)),
    CHARACTER_SOURCE: ("java.lang.Character", ("Subset", "UnicodeBlock")),
    (JAVA_BASE / "java/util/Locale.java").as_posix(): ("java.util.Locale", ("Builder",)),
    "frameworks/base/core/java/android/os/ParcelFileDescriptor.java":
        ("android.os.ParcelFileDescriptor", ("AutoCloseInputStream", "AutoCloseOutputStream")),
}
BOOT_FRAGMENT_APIS = {
    "java.lang.Character": ("import java.util.HashMap;\nimport java.util.Locale;\nimport java.util.Map;\n", ""),
    "java.util.Locale": ("import sun.util.locale.*;\n", """
    abstract String getLanguage();
    abstract String getScript();
    abstract String getCountry();
    abstract String getVariant();
    abstract LocaleExtensions getLocaleExtensions();
    static native Locale getInstance(BaseLocale base, LocaleExtensions extensions);
"""),
    "android.os.ParcelFileDescriptor": ("import java.io.*;\n", """
    abstract FileDescriptor getFileDescriptor();
    abstract boolean canDetectErrors();
    abstract void checkError() throws IOException;
    abstract void close() throws IOException;
"""),
}
SPARSE_LIBCORE_ROOTS = (JAVA_BASE, LIBCORE_LUNI, LIBCORE_JSON, LIBCORE_DALVIK, LIBCORE_XML)
SPARSE_FRAMEWORK_ROOTS = ("frameworks/base/core/java", "frameworks/base/graphics/java",
                          "frameworks/base/media/java", "frameworks/base/location/java",
                          "frameworks/base/apex/jobscheduler/framework/java",
                          "frameworks/base/opengl/java", "frameworks/base/libs/hwui/apex/java",
                          "frameworks/base/mime/java", "frameworks/base/keystore/java",
                          "frameworks/base/rs/java",
                          "frameworks/base/packages/NetworkSecurityConfig/platform/src")
CONNECTIVITY_PROJECT = "packages/modules/Connectivity"
WIFI_PROJECT = "packages/modules/Wifi"
WIFI_REVISION = "67beff9acf0e91046d2a9a36a68cb06ef263d1f1"  # android-17.0.0_r1
WIFI_SOURCES = {
    "AnqpInformationElement.java": "565f496f653ac76d3c6a75da4512ba37388fd3726cdf85e676f1615da58e5661",
    "WifiSsid.java": "a7a2bbcc8769f6bfe14d0ad7affccb8da16d9aed72132cda3d1b0f56184aa287",
    "SupplicantState.java": "9ed6f5c024cc878f6a42be069fb241cc0ee3f7ebb98093767f02c94df66519f4",
    "ScanResult.java": "087a746525cc1c012f0ccbe0794cd1b7f0aa9964c7b75553f299390555d2fc5f",
    "MloLink.java": "61c4ae155d97ba8d54becd2e0e2e3b3ca220906dd0343cd50055c0b747e4ddcf",
    "WifiInfo.java": "a81a51deac8a566f83f83c2e45c109867ea0bdce685cfec8438f985946a19728",
    "WifiManager.java": "c48f5c3282136520698aae59e00615b1bb3c9169641ede5643c78287aba40d6f",
}
BLUETOOTH_PROJECT = "packages/modules/Bluetooth"
NFC_PROJECT = "packages/modules/Nfc"
# Pin the Java files used from the release when these modular projects are absent
# from the sparse checkout.
MODULAR_JAVA_SOURCES = {
    BLUETOOTH_PROJECT: {
        "framework/java/android/bluetooth/le/TransportDiscoveryData.java":
            "859e2517ea15ee821e2a52762b05c8b4dde03b50d171ec2ae026c84deb71d0b4",
        "framework/java/android/bluetooth/le/TransportBlock.java":
            "bcdb0fd958af06e7f2036eefd2f2830c5f33027303ea473f74b755f87f75c452",
        "framework/java/android/bluetooth/BluetoothGattIncludedService.java":
            "91121777131a6a038218fb64313351288088a32774487cbf7533245be361b477",
        "framework/java/android/bluetooth/BluetoothAdapter.java":
            "c6bb4a8825a4d03e1e3b302cfc1726dcc4c175aba930b8d7f5f6fdf3054e0abf",
        "framework/java/android/bluetooth/BluetoothClass.java":
            "751150d7ffe940aa70b5be482f6faf1bb90721c7968f02e33fbdbc0b3337b06f",
        "framework/java/android/bluetooth/BluetoothDevice.java":
            "fc45652341e67ac437e9fd3787a33ce3f2739ee44a40cdbc9ee266f11c1b410a",
        "framework/java/android/bluetooth/BluetoothGatt.java":
            "7aef283b80883257316d139ec5ccaed26bd1c82f624bde22bd88c2b8f24dcf08",
        "framework/java/android/bluetooth/BluetoothGattCallback.java":
            "2d7e4dda6a695df5824e315f5c5fee5ac82a5e7c2e2d04d1ea7d4914f741b110",
        "framework/java/android/bluetooth/BluetoothGattCharacteristic.java":
            "253aac5910668487d9e1ce9c82eb90ab0f360f0f73cbb5610396f2f4e6e80965",
        "framework/java/android/bluetooth/BluetoothGattDescriptor.java":
            "eb5f1a543fa7dca95578bb3587e0763303cc70631eb0c1b2e7519c0cf4b65ec9",
        "framework/java/android/bluetooth/BluetoothGattServer.java":
            "00ea07f8a86885eb14869b53330eec1f88ffa70323d3babbe57f8cbf4bf9b122",
        "framework/java/android/bluetooth/BluetoothGattServerCallback.java":
            "c749c60fef7d5798602b6ab9569530e6ef70f8d1ebc315d3c673181446b1d8e5",
        "framework/java/android/bluetooth/BluetoothGattService.java":
            "7bff5672fd6b82029a4d14f5ae0d94efcc45cd47eece8b371361a9cd46c74994",
        "framework/java/android/bluetooth/BluetoothHeadset.java":
            "ca679b23f2cdcb92d895f819727933851ecf3873eae8f3517d23ba0a07dc10dd",
        "framework/java/android/bluetooth/BluetoothManager.java":
            "6e9f2d0fe15d8aa2243c2885ad3624d8255c9eb0f49f190dda6469a232765adc",
        "framework/java/android/bluetooth/BluetoothProfile.java":
            "aaa82fc7a9ce55071383a1952155195c4e9b8ccb2be0bc267987d4b025fe8c45",
        "framework/java/android/bluetooth/BluetoothSocket.java":
            "bbb88ad38e2dc6871b3c590fb75e3af24216ee204c8ba18999b8d96df31328f4",
        "framework/java/android/bluetooth/BluetoothStatusCodes.java":
            "31a33dc117a460a2ad2b4f375247607e43af85379e9a09c3465dd817abb58477",
        "framework/java/android/bluetooth/BluetoothUuid.java":
            "abc1ca83e880ada8eb57ec7b7e678e879cfbd6bbfc07a7c36eb9d7f6d00d27dd",
        "framework/java/android/bluetooth/le/AdvertiseCallback.java":
            "9ec92e1edbecd7a3c28f4f2797626c28460ac5d728efb420b596a760000f690b",
        "framework/java/android/bluetooth/le/AdvertiseData.java":
            "0333621e557ceb1d6a19c4c6a8d96630d7f785f2319aa15f898835685f7dbb9a",
        "framework/java/android/bluetooth/le/AdvertiseSettings.java":
            "55c120ca0f2259f2569ccdf936070860db9a8832ddd624dccca6d5098fc55854",
        "framework/java/android/bluetooth/le/BluetoothLeAdvertiser.java":
            "eab90c6fb4d2ff4aa2d5d4f2235e33e66e5f424155093f90328ba6ff10143ff0",
        "framework/java/android/bluetooth/le/BluetoothLeScanner.java":
            "4ed66da2acc99b313b72bae30bd724bf6a51d6bc5c28b4615843c7deac3ca618",
        "framework/java/android/bluetooth/le/BluetoothLeUtils.java":
            "903cc8ef0cdfcc2a5da555928fd7cb48ffbeafd3efbbaecaee22ef57412f9bd9",
        "framework/java/android/bluetooth/le/ScanCallback.java":
            "72fc8c94480052a9c41bb7f55146591234195f32e86b33e68e6f13825e5366f9",
        "framework/java/android/bluetooth/le/ScanFilter.java":
            "c51a9bcae4c6f48d179d8714fd2df28f20ae470b1d9b9f09c3a5496a3435ed88",
        "framework/java/android/bluetooth/le/ScanRecord.java":
            "5b313a61d803d7fa7cdb0f4a1b7eceab53501dc01f27bc9baca7bc1ad89849cc",
        "framework/java/android/bluetooth/le/ScanResult.java":
            "35c4886cd57a83f8097c07ffa7311444b58936e758ae9cfc79026859383bbdd7",
        "framework/java/android/bluetooth/le/ScanSettings.java":
            "427f63f33a5aad98cd123fbdd378501c56c956c75f0fa9474e76915da74c6cb9",
    },
    NFC_PROJECT: {
        "framework/java/android/nfc/AvailableNfcAntenna.java":
            "2d197c7f7969039ac83b60f567bec30160e04e99f0a31fb12a7a5a810c71d54a",
        "framework/java/android/nfc/FormatException.java":
            "a53a110de073269d35ada87ed7df3ca61137086dd994ccc5b1f6a6c486f59cd5",
        "framework/java/android/nfc/NdefMessage.java":
            "51c27643a468992bd56bd9c407134339987af562cb4f3c9983e6e222001fc930",
        "framework/java/android/nfc/NdefRecord.java":
            "33c75dad962041e27eaae26ac32905009c0d9a4b9277bce43b6c9d64134d3e59",
        "framework/java/android/nfc/NfcAdapter.java":
            "8561a6f230460a6f72ed3d4ac364e2ad2efd95ab6b0046fab6af9602be2f3835",
        "framework/java/android/nfc/NfcAntennaInfo.java":
            "ab270d84cef02977c2d2e668c43c6ac0178c47308aac562139f5d2120ee99bca",
        "framework/java/android/nfc/NfcManager.java":
            "7aa262d6dc36176eb3695e857fa3f6b9ad2467a611734fe7d7b32bca44354333",
        "framework/java/android/nfc/Tag.java":
            "a65a3e95ee6bd1cdc2aeea91f0ae45941226b1466fd0390be7ab46409c19bf14",
        "framework/java/android/nfc/TagLostException.java":
            "c5079b0ea149e413e53d1c3f2382e31974f34ce7b421d26668dbd9f2c2824027",
        "framework/java/android/nfc/tech/BasicTagTechnology.java":
            "5594698c5faa8f11e2140d3701a81e67f0a47cad5cf50e1042a1568c4d907193",
        "framework/java/android/nfc/tech/IsoDep.java":
            "15b962ad57391844dff08b75840fac5ff01829a608e031d053420449211816f7",
        "framework/java/android/nfc/tech/MifareClassic.java":
            "54f9caaaaadb968ec221fed88845a98f6f3f4a4566612ee87293f05d7c6b2d07",
        "framework/java/android/nfc/tech/MifareUltralight.java":
            "1f432f82106b61e89d4dbd4583cbd2cf33e8ea6a703d825c896ca77433dfa14b",
        "framework/java/android/nfc/tech/Ndef.java":
            "0460ed9c4b4b083ba4594f50733ccf214a9411d57bddda892c19af944ccbee01",
        "framework/java/android/nfc/tech/NfcA.java":
            "c3e2c3b246e15da0aa0bdba0408ab98598bf778fafb99fa71f8303a475a00ebd",
        "framework/java/android/nfc/tech/NfcB.java":
            "5d3aedb607d9b70a68074bf4c0b9d63b762ceb431253fb25bf364ad48a00d4b7",
        "framework/java/android/nfc/tech/NfcF.java":
            "a5f62eeec487a83ee5cede9f69e1305dc9b2c2e5643338de732548d27427e18c",
        "framework/java/android/nfc/tech/NfcV.java":
            "87ca4c160d2c8ca21448a56c86d2ce7045395ef947bb3aabb6454c70edb0a47b",
        "framework/java/android/nfc/tech/TagTechnology.java":
            "6fe7451829bd6c39dbfdf473e23a6d0da1595f23bfff57daf01b23e88fcd26f1",
    },
}
APACHE_HTTP_PROJECT = "external/apache-http"
MEDIA_PROVIDER_PROJECT = "packages/providers/MediaProvider"
UPSTREAM_JAVA_PROJECTS = ("frameworks/base/", "libcore/", CONNECTIVITY_PROJECT + "/",
                          WIFI_PROJECT + "/", BLUETOOTH_PROJECT + "/", NFC_PROJECT + "/",
                          APACHE_HTTP_PROJECT + "/", MEDIA_PROVIDER_PROJECT + "/")
PROGRAM_GROUPS = ("framework", "java-base", "java-xml", "services")
SPARSE_CONNECTIVITY_ROOT = CONNECTIVITY_PROJECT + "/staticlibs/framework"
CONNECTIVITY_FRAMEWORK_T = CONNECTIVITY_PROJECT + "/framework-t/src"
SPARSE_SOURCE_ROOTS = {
    "libcore": SPARSE_LIBCORE_ROOTS,
    "frameworks/base": SPARSE_FRAMEWORK_ROOTS,
    CONNECTIVITY_PROJECT: (SPARSE_CONNECTIVITY_ROOT, CONNECTIVITY_FRAMEWORK_T),
}
AIDL_PROJECTS = {
    "frameworks/base": "frameworks/base/core/java",
    "frameworks/native": "frameworks/native/libs/permission/aidl",
}
SPARSE_SOURCE_MIRRORS = {
    "frameworks/base/core/java/android/service/notification/StatusBarNotification.java":
        "937-status-bar-source-mirror.patch",
    "frameworks/base/media/java/android/media/AudioAttributes.java":
        "949-audio-attributes-source-mirror.patch",
    f"{SPARSE_CONNECTIVITY_ROOT}/com/android/net/module/util/CollectionUtils.java":
        "985-connectivity-collection-utils-source-mirror.patch",
    f"{SPARSE_CONNECTIVITY_ROOT}/com/android/net/module/util/NetworkCapabilitiesUtils.java":
        "986-network-capabilities-utils-source-mirror.patch",
    f"{CONNECTIVITY_FRAMEWORK_T}/android/app/usage/NetworkStatsManager.java":
        "1081-network-stats-source-mirror.patch",
}
FRAMEWORK_ARCHIVE = "aosp17_upstream_framework.jar"
FRAMEWORK_DEX = "aosp17_upstream_framework.dex"  # Existing consumers of the same archive.
FRAMEWORK_JAR = "aosp17_upstream_framework_classes.jar"
SERVICES_DEX = "aosp17_upstream_services.dex"
SERVICES_JAR = "aosp17_upstream_services_classes.jar"
FRAMEWORK_RES = "framework-res-upstream.apk"
PROVENANCE = "framework_provenance.json"
VIBRATOR_AIDL = "vibrator/aidl/android/hardware/vibrator/IVibrator.aidl"
VIBRATOR_AIDL_SHA256 = "93ac3a7d5a67b29d7c38ff03845648bec95a8f470f83d302b129fd81f078326f"
DEBIAN_MIME_TYPES_SHA256 = "2e4805b0a9a4ce58fa18f6758d1b74cb51866550a9d2df33b8e09048d6a05e8c"
ARTIFACTS = (FRAMEWORK_DEX, FRAMEWORK_ARCHIVE, FRAMEWORK_JAR, SERVICES_DEX, FRAMEWORK_RES, PROVENANCE)
HUNK = re.compile(rb"@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@(?: .*)?\n")
RESOURCE_FLAG = re.compile(rb'\bandroid:featureFlag\s*=\s*"!?([\w.]+)"')
SYMBOL_FLAG = re.compile(rb"@android\.annotation\.FlaggedApi\(([\w.]+)\.Flags\.(FLAG_[A-Z0-9_]+)\)")
METHODS_TO_AUDIT = (
    "android.app.Activity",
    "android.content.Intent",
    "android.content.res.Resources",
    "android.graphics.Bitmap",
    "android.graphics.Canvas",
    "android.graphics.Paint",
    "android.graphics.Path",
    "android.os.Looper",
    "android.view.LayoutInflater",
    "android.view.MotionEvent",
    "android.view.View",
    "android.view.ViewGroup",
    "android.view.ViewRootImpl",
    "android.view.inputmethod.InputMethodManager",
    "android.widget.FrameLayout",
    "android.widget.LinearLayout",
    "android.widget.RemoteViews",
    "android.widget.TextView",
    "com.android.internal.policy.PhoneWindow",
    "com.android.server.IntentResolver",
)

# SDK 36 exposes the public classes but omits these platform members. The
# projections are only javac inputs and are built from the SDK classfiles.
HIDDEN_METHODS = {
    "android/content/res/AssetManager": ("frameworks/base/core/java/android/content/res/AssetManager.java", (
        ("xmlBlockGone", "(I)V", False),
    )),
    "android/os/Parcel": ("frameworks/base/core/java/android/os/Parcel.java", (
        ("adoptClassCookies", "(Landroid/os/Parcel;)V", False),
        ("compareData", "(Landroid/os/Parcel;)I", False),
        ("destroy", "()V", False),
        ("hasBinders", "()Z", False),
        ("hasFileDescriptors", "(Ljava/lang/Object;)Z", True),
        ("hasReadWriteHelper", "()Z", False),
        ("pushAllowFds", "(Z)Z", False),
        ("readString8", "()Ljava/lang/String;", False),
        ("readCharSequence", "()Ljava/lang/CharSequence;", False),
        ("readArrayMap", "(Landroid/util/ArrayMap;Ljava/lang/ClassLoader;)V", False),
        ("restoreAllowFds", "(Z)V", False),
        ("writeArrayMap", "(Landroid/util/ArrayMap;)V", False),
        ("writeArrayMapInternal", "(Landroid/util/ArrayMap;)V", False),
        ("writeCharSequence", "(Ljava/lang/CharSequence;)V", False),
        ("writeString8", "(Ljava/lang/String;)V", False),
    )),
    "android/os/ParcelFileDescriptor": ("frameworks/base/core/java/android/os/ParcelFileDescriptor.java", (
        ("seekTo", "(J)J", False),
    )),
    "android/graphics/ColorSpace": ("frameworks/base/graphics/java/android/graphics/ColorSpace.java", (
        ("get", "(I)Landroid/graphics/ColorSpace;", True),
        ("getNativeInstance", "()J", False),
    )),
    "android/graphics/Bitmap": ("frameworks/base/graphics/java/android/graphics/Bitmap.java", (
        ("checkRecycled", "(Ljava/lang/String;)V", False),
        ("createScaledAshmemBitmap", "(Landroid/graphics/Bitmap;IIZ)Landroid/graphics/Bitmap;", True),
        ("getDefaultDensity", "()I", True),
        ("getNinePatchInsets", "()Landroid/graphics/NinePatch$InsetStruct;", False),
        ("getNativeInstance", "()J", False),
        ("getOpticalInsets", "(Landroid/graphics/Rect;)V", False),
        ("scaleFromDensity", "(III)I", True),
    )),
    "android/graphics/Mesh": ("frameworks/base/graphics/java/android/graphics/Mesh.java", (
        ("getNativeWrapperInstance", "()J", False),
    )),
    "android/graphics/ColorFilter": ("frameworks/base/graphics/java/android/graphics/ColorFilter.java", (
        ("getNativeInstance", "()J", False),
    )),
    "android/graphics/Typeface": ("frameworks/base/graphics/java/android/graphics/Typeface.java", (
        ("createFromTypefaceWithVariation",
         "(Landroid/graphics/Typeface;Ljava/util/List;)Landroid/graphics/Typeface;", True),
        ("getNativeInstance", "()J", False),
        ("isSupportedAxes", "(I)Z", False),
    )),
    "android/graphics/fonts/Font": ("frameworks/base/graphics/java/android/graphics/fonts/Font.java", (
        ("getNativePtr", "()J", False),
    )),
    "android/graphics/fonts/FontStyle": ("frameworks/base/graphics/java/android/graphics/fonts/FontStyle.java", (
        ("getMatchScore", "(Landroid/graphics/fonts/FontStyle;)I", False),
    )),
    "android/graphics/fonts/FontFamily": ("frameworks/base/graphics/java/android/graphics/fonts/FontFamily.java", (
        ("getNativePtr", "()J", False),
    )),
    "android/graphics/fonts/Font$Builder": ("frameworks/base/graphics/java/android/graphics/fonts/Font.java", (
        ("createBuffer", "(Landroid/content/res/AssetManager;Ljava/lang/String;ZI)Ljava/nio/ByteBuffer;", True),
    )),
    "android/graphics/fonts/SystemFonts": ("frameworks/base/graphics/java/android/graphics/fonts/SystemFonts.java", (
        ("getSystemPreinstalledFontConfig", "()Landroid/text/FontConfig;", True),
        ("getSystemPreinstalledFontConfigFromLegacyXml", "()Landroid/text/FontConfig;", True),
        ("buildSystemFallback", "(Landroid/text/FontConfig;)Ljava/util/Map;", True),
        ("buildSystemTypefaces", "(Landroid/text/FontConfig;Ljava/util/Map;)Ljava/util/Map;", True),
    )),
    "android/graphics/ImageDecoder": ("frameworks/base/graphics/java/android/graphics/ImageDecoder.java", (
        ("createSource", "(Landroid/content/res/Resources;Ljava/io/InputStream;I)Landroid/graphics/ImageDecoder$Source;", True),
    )),
    "android/provider/FontsContract": ("sdk/android/provider/FontsContract.java", (
        ("getFontSync", "(Landroid/provider/FontRequest;)Landroid/graphics/Typeface;", True),
    )),
    "android/animation/AnimatorInflater": ("frameworks/base/core/java/android/animation/AnimatorInflater.java", (
        ("loadAnimator", "(Landroid/content/res/Resources;Landroid/content/res/Resources$Theme;IF)Landroid/animation/Animator;", True),
    )),
    "android/animation/PropertyValuesHolder": ("frameworks/base/core/java/android/animation/PropertyValuesHolder.java", (
        ("getValueType", "()Ljava/lang/Class;", False),
    )),
    "android/animation/AnimatorSet": ("frameworks/base/core/java/android/animation/AnimatorSet.java", (
        ("canReverse", "()Z", False),
    )),
    "android/graphics/text/MeasuredText": ("frameworks/base/graphics/java/android/graphics/text/MeasuredText.java", (
        ("getChars", "()[C", False),
        ("getNativePtr", "()J", False),
    )),
    "android/content/Intent": ("frameworks/base/core/java/android/content/Intent.java", (
        ("maybeMarkAsMissingCreatorToken", "(Ljava/lang/Object;)V", True),
    )),
    "android/text/TextUtils": ("frameworks/base/core/java/android/text/TextUtils.java", (
        ("nullIfEmpty", "(Ljava/lang/String;)Ljava/lang/String;", True),
    )),
    "android/view/MotionEvent": ("frameworks/base/core/java/android/view/MotionEvent.java", (
        ("scale", "(F)V", False),
    )),
    "android/view/WindowManager$LayoutParams": ("frameworks/base/core/java/android/view/WindowManager.java", (
        ("scale", "(F)V", False),
    )),
    "android/util/Xml": ("sdk/android/util/Xml.java", (
        ("newFastPullParser", "()Lcom/android/modules/utils/TypedXmlPullParser;", True),
        ("newFastSerializer", "()Lcom/android/modules/utils/TypedXmlSerializer;", True),
    )),
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def upstream_git(repo, *args, **options):
    # Prevent partial clones from fetching objects into the read-only tree.
    return subprocess.run(("git", "--no-optional-locks", "-C", repo, *args),
                          env={**os.environ, "GIT_NO_LAZY_FETCH": "1"},
                          capture_output=True, **options)


def track_git_head(repo, inputs):
    git_entry = repo / ".git"
    loose_head = git_entry / "HEAD"
    if loose_head in inputs or git_entry in inputs:
        return
    if git_entry.is_file():
        inputs.add(git_entry)
    if loose_head.is_file():
        inputs.add(loose_head)
    ref = upstream_git(repo, "symbolic-ref", "--quiet", "HEAD", text=True).stdout.strip()
    paths = ["HEAD", "packed-refs", ref] if ref else ["HEAD"]
    result = upstream_git(repo, "rev-parse", "--path-format=absolute",
                          *(arg for path in paths for arg in ("--git-path", path)),
                          text=True, check=True)
    for name in result.stdout.splitlines():
        path = Path(name)
        # In a packed checkout the loose reference can appear on the next commit.
        inputs.add(next(p for p in (path, *path.parents) if p.exists()))


def track_source_directory(directory, inputs):
    # A directory timestamp catches newly checked out sources, including when a
    # sparse subtree first appears under an existing ancestor.
    inputs.add(next(p for p in (directory, *directory.parents) if p.is_dir()))


def read_sparse_source(args, name, inputs, project, source_root):
    """Read the checkout's exact Git blob without modifying the sparse checkout."""
    repo = args.aosp_root / project
    track_git_head(repo, inputs)
    tree_path = Path(name).relative_to(project).as_posix()
    commit, blob = upstream_git(repo, "rev-parse", "HEAD", f"HEAD:{tree_path}",
                                text=True, check=True).stdout.splitlines()
    track_source_directory((args.aosp_root / name).parent, inputs)
    # Only use the SDK source bundle when Git confirms that every byte matches
    # the selected upstream blob.
    def matches(data):
        algorithm = "sha1" if len(blob) == 40 else "sha256"
        checksum = hashlib.new(algorithm, f"blob {len(data)}\0".encode("ascii"))
        checksum.update(data)
        return checksum.hexdigest() == blob

    cache = args.out_dir / ".upstream-sources" / blob
    if cache.is_file():
        data = cache.read_bytes()
        if matches(data):
            inputs.add(cache)
            return data
    local = upstream_git(repo, "cat-file", "blob", blob)
    if local.returncode == 0:
        return local.stdout
    mirror = args.sdk_sources / Path(name).relative_to(source_root)
    if mirror.is_file():
        data = mirror.read_bytes()
        if matches(data):
            inputs.add(mirror)
            return data
        if name in SPARSE_SOURCE_MIRRORS:
            mirror_patch = PROFILE / "patches" / SPARSE_SOURCE_MIRRORS[name]
            inputs.update((mirror, mirror_patch))
            staged = {name: data}
            apply_patch(mirror_patch, staged)
            if matches(staged[name]):
                return staged[name]

    url = f"https://android.googlesource.com/platform/{project}/+/{commit}/{tree_path}?format=TEXT"
    return cached_upstream_source(args, inputs, url, blob, matches)


def cached_upstream_source(args, inputs, url, cache_key, matches):
    cache = args.out_dir / ".upstream-sources" / cache_key
    if cache.is_file():
        data = cache.read_bytes()
        if matches(data):
            inputs.add(cache)
            return data
    with urlopen(url, timeout=30) as response:
        data = base64.b64decode(response.read(), validate=True)
    if not matches(data):
        raise ValueError(f"{url}: does not match the selected upstream source")
    cache.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=cache.parent, delete=False) as staged_blob:
        staged_blob.write(data)
    Path(staged_blob.name).replace(cache)
    inputs.add(cache)
    return data


def read_release_source(args, inputs, project, name, expected):
    path = args.aosp_root / project / name
    track_source_directory(path.parent, inputs)
    if path.is_file():
        inputs.add(path)
        data = path.read_bytes()
        if digest(data) != expected:
            raise ValueError(f"{path}: does not match the Android 17 release source")
        return data
    url = f"https://android.googlesource.com/platform/{project}/+/refs/tags/android-17.0.0_r1/{name}?format=TEXT"
    return cached_upstream_source(args, inputs, url, expected, lambda data: digest(data) == expected)


def read_upstream_java(args, name, inputs):
    path = args.aosp_root / name
    if name.startswith(f"{WIFI_PROJECT}/framework/java/android/net/wifi/") and path.name in WIFI_SOURCES:
        expected = WIFI_SOURCES[path.name]

        def matches(data):
            return digest(data) == expected

        if path.is_file():
            data = path.read_bytes()
            if matches(data):
                inputs.add(path)
                return data
        tree_path = Path(name).relative_to(WIFI_PROJECT).as_posix()
        url = f"https://android.googlesource.com/platform/{WIFI_PROJECT}/+/{WIFI_REVISION}/{tree_path}?format=TEXT"
        return cached_upstream_source(args, inputs, url, expected, matches)
    for project, sources in MODULAR_JAVA_SOURCES.items():
        if name.startswith(project + "/"):
            relative = Path(name).relative_to(project).as_posix()
            expected = sources.get(relative)
            if expected is not None:
                return read_release_source(args, inputs, project, relative, expected)
    if not path.is_file():
        for project, roots in SPARSE_SOURCE_ROOTS.items():
            for root in roots:
                if name.startswith(f"{root}/"):
                    return read_sparse_source(args, name, inputs, project, root)
    inputs.add(path)
    return path.read_bytes()


def directory_sources(aosp_root, directory, recursive, inputs):
    root = aosp_root / directory
    track_source_directory(root, inputs)
    files = set()
    for path, _, names in os.walk(root):
        folder = Path(path)
        inputs.add(folder)
        files.update((folder / name).relative_to(aosp_root).as_posix()
                     for name in names if name.endswith(".java"))
        if not recursive:
            break

    # Some of the AOSP checkout is sparse. Enumerating the pinned Git tree
    # makes a package selection independent of which sources were checked out.
    for project, roots in SPARSE_SOURCE_ROOTS.items():
        repo = aosp_root / project
        if not (repo / ".git").exists() or not any(directory.is_relative_to(p) for p in roots):
            continue
        track_git_head(repo, inputs)
        relative = directory.relative_to(project)
        options = ("-r",) if recursive else ()
        result = upstream_git(repo, "ls-tree", *options, "--name-only", "-z", "HEAD",
                              "--", relative.as_posix() + "/", check=True)
        files.update(f"{project}/{name}" for name in os.fsdecode(result.stdout).split("\0")
                     if name.endswith(".java"))
        break
    return sorted(files)


def profile_sources(aosp_root, inputs, manifest=PROFILE / "sources.txt"):
    groups = defaultdict(list)
    directories = defaultdict(list)
    exclusions = defaultdict(set)
    group = None
    for number, line in enumerate(manifest.read_text(encoding="utf-8").splitlines(), 1):
        line = line.partition("#")[0].strip()
        if not line:
            continue
        if line in ("[framework]", "[java-base]", "[java-xml]", "[services]", "[annotations]", "[sdk-support]",
                    "[runtime-support]", "[aconfig]", "[aidl]", "[patches]"):
            group = line[1:-1]
            continue
        parts = line.split(maxsplit=1)
        directive, name = parts if line.startswith("@") and len(parts) == 2 else ("", line)
        path = PurePosixPath(name)
        if group is None or not path.parts or path.is_absolute() or ".." in path.parts or path.as_posix() != name:
            raise ValueError(f"{manifest}:{number}: invalid source path {name!r}")
        if not directive and not name.startswith("@"):
            groups[group].append(name)
        elif group in PROGRAM_GROUPS and directive in ("@dir", "@package"):
            directories[group].append((path, directive == "@dir"))
        elif group in PROGRAM_GROUPS and directive == "@exclude":
            if name in exclusions[group]:
                raise ValueError(f"{manifest}:{number}: repeated source exclusion {name}")
            exclusions[group].add(name)
        else:
            raise ValueError(f"{manifest}:{number}: unsupported source directive {line!r}")
    seen = set()
    for group in sorted(groups.keys() | directories.keys() | exclusions.keys()):
        expanded = []
        for directory, recursive in directories[group]:
            java_files = directory_sources(aosp_root, directory, recursive, inputs)
            if not java_files:
                raise ValueError(f"{manifest}: no Java files under {directory}")
            expanded.extend(java_files)
        missing = exclusions[group].difference(expanded)
        if missing:
            raise ValueError(f"{manifest}: exclusions outside selected directories: {sorted(missing)}")
        groups[group].extend(name for name in sorted(expanded) if name not in exclusions[group])
        for name in groups[group]:
            if name in seen:
                raise ValueError(f"{manifest}: duplicate source {name}")
            seen.add(name)
    for name in ("framework", "services"):
        if not groups[name]:
            raise ValueError(f"{manifest}: empty {name} group")
    return groups


def apply_patch(path, sources):
    """Apply exact text hunks at their declared line numbers, in memory."""
    data = path.read_bytes()
    lines = data.splitlines(keepends=True)
    position = 0
    changes = {}
    if not lines:
        raise ValueError(f"{path}: empty patch")
    while position < len(lines):
        old = lines[position]
        new = lines[position + 1] if position + 1 < len(lines) else b""
        if not old.startswith(b"--- a/") or not new.startswith(b"+++ b/"):
            raise ValueError(f"{path}:{position + 1}: expected unified file headers")
        name = old[6:].removesuffix(b"\n").decode("utf-8")
        if name not in sources or new != f"+++ b/{name}\n".encode() or name in changes:
            raise ValueError(f"{path}:{position + 1}: invalid or repeated Java target {name!r}")
        original = sources[name].splitlines(keepends=True)
        result = []
        consumed = inserted = removed = hunks = 0
        position += 2
        while position < len(lines) and lines[position].startswith(b"@@"):
            number = position + 1
            match = HUNK.fullmatch(lines[position])
            if not match:
                raise ValueError(f"{path}:{number}: malformed hunk header")
            old_line, old_size, new_line, new_size = (
                int(value) if value is not None else 1 for value in match.groups()
            )
            old_start = old_line - (old_size != 0)
            new_start = new_line - (new_size != 0)
            if old_start < consumed or old_start + old_size > len(original):
                raise ValueError(f"{path}:{number}: hunk outside {name}")
            result.extend(original[consumed:old_start])
            if new_start != len(result):
                raise ValueError(f"{path}:{number}: incorrect new line number in {name}")
            consumed = old_start
            old_remaining, new_remaining = old_size, new_size
            position += 1
            while old_remaining or new_remaining:
                line = lines[position] if position < len(lines) else b""
                prefix, content = line[:1], line[1:]
                if prefix in (b" ", b"-") and old_remaining and original[consumed] == content:
                    consumed += 1
                    old_remaining -= 1
                elif prefix != b"+":
                    raise ValueError(f"{path}:{position + 1}: exact hunk match failed in {name}")
                if prefix in (b" ", b"+"):
                    if not new_remaining or not content.endswith(b"\n"):
                        raise ValueError(f"{path}:{position + 1}: invalid new hunk line in {name}")
                    result.append(content)
                    new_remaining -= 1
                inserted += prefix == b"+"
                removed += prefix == b"-"
                position += 1
            hunks += 1
        if not hunks or not (inserted or removed):
            raise ValueError(f"{path}: no edits for {name}")
        sources[name] = b"".join(result + original[consumed:])
        changes[name] = {"added": inserted, "removed": removed}
    return {"sha256": digest(data), "files": changes,
            "added": sum(x["added"] for x in changes.values()),
            "removed": sum(x["removed"] for x in changes.values())}


def stage_java(destination, relative, data):
    file = destination / relative
    file.parent.mkdir(parents=True, exist_ok=True)
    file.write_bytes(data)
    return file


def java_base_path(name):
    source = Path(name)
    base = LIBCORE_LUNI if source.is_relative_to(LIBCORE_LUNI) else JAVA_BASE
    relative = source.relative_to(base)
    return JAVA_BASE_ADAPTERS.get(relative, relative)


def pack_framework_resources(linked, destination):
    """Reduce the contiguous staging buffer needed to mount the framework APK."""
    with zipfile.ZipFile(linked) as source, zipfile.ZipFile(destination, "w") as output:
        for entry in source.infolist():
            data = source.read(entry)
            if entry.filename == "resources.arsc":
                output.writestr(entry, data, zipfile.ZIP_DEFLATED, compresslevel=9)
            else:
                if entry.compress_type == zipfile.ZIP_STORED:
                    offset = output.fp.tell() + 30 + len(entry.filename.encode("utf-8")) + len(entry.extra)
                    if offset % 4:
                        # Preserve four-byte alignment for mmap of stored assets.
                        padding = -(offset + 6) % 4
                        entry.extra += struct.pack("<HHH", 0xd935, 2 + padding, 4) + bytes(padding)
                output.writestr(entry, data)


def build_resources(args, stage, inputs):
    """Follow core/res/Android.bp for the offline framework resource package."""
    root = args.aosp_root / "frameworks/base/core/res"
    manifest = root / "AndroidManifest.xml"
    remote_manifest = root / "RemoteThemeColorsAndroidManifest.xml"
    remote = root / "remote_color_resources_res"
    folders = (root / "res", root / "assets", remote / "values")
    resource_paths = {manifest, remote_manifest, remote / "symbols.xml"}
    for folder in folders:
        inputs.add(folder)
        for path in folder.rglob("*"):
            if path.is_dir():
                inputs.add(path)
            elif path.is_file() and not path.name.startswith("."):
                resource_paths.add(path)
    inputs.update(resource_paths)

    flags = set()
    records = []
    for path in sorted(resource_paths):
        data = path.read_bytes()
        if path.suffix == ".xml" and not path.is_relative_to(root / "assets"):
            flags.update(name.decode("ascii") for name in RESOURCE_FLAG.findall(data))
        records.append({"path": path.relative_to(args.aosp_root).as_posix(), "kind": "verbatim",
                        "sha256": digest(data), "added": 0, "removed": 0})
    # Resource qualifiers require read-only flags. Match the disabled aconfig
    # defaults used by this offline Java profile.
    flag_values = ",".join(f"{name}:ro=false" for name in sorted(flags))
    flag_args = ["--feature-flags", flag_values] if flags else []

    remote_compiled = stage / "remote-color.zip"
    remote_apk = stage / "remote-color.apk"
    run(args.aapt2, "compile", "--dir", remote, "-o", remote_compiled)
    run(args.aapt2, "link", "--manifest", remote_manifest, "-o", remote_apk, remote_compiled)

    generated_res = stage / "generated-res"
    with zipfile.ZipFile(remote_apk) as apk:
        stage_java(generated_res, "raw/remote_views_color_resources.arsc", apk.read("resources.arsc"))
    stage_java(generated_res, "values/symbols.xml", (remote / "symbols.xml").read_bytes())
    remote_extra = stage / "remote-extra.zip"
    run(args.aapt2, "compile", "--dir", generated_res, "-o", remote_extra)

    compiled = stage / "framework-res.zip"
    # Preserve ordinary PNG bytes. AAPT2 still compiles NinePatch metadata.
    run(args.aapt2, "compile", "--no-crunch", *flag_args, "--dir", root / "res", "-o", compiled)
    classes = stage / "resource-symbols"
    classes.mkdir()
    linked = stage / "framework-res-linked.apk"
    run(args.aapt2, "link", "-x", "--manifest", manifest, "-A", root / "assets", *flag_args,
        "--min-sdk-version", "26", "--target-sdk-version", "36",
        "--private-symbols", "com.android.internal", "--no-auto-version", "--auto-add-overlay",
        "--enable-sparse-encoding", "--java", classes, "-o", linked,
        compiled, remote_extra)
    pack_framework_resources(linked, stage / FRAMEWORK_RES)
    return sorted(classes.rglob("*.java")), records, sorted(flags)


def generate_flags(inputs, destination):
    """Emit the aconfig API with the offline profile's flags disabled."""
    flags = defaultdict(dict)
    for name, data in inputs.items():
        source = data.decode("utf-8")
        package = re.search(r'^package:\s*"([\w.]+)"', source, re.MULTILINE)
        names = re.findall(r'^[ \t]+name:\s*"([a-z][a-z0-9_]*)"', source, re.MULTILINE)
        if not package or not names:
            raise ValueError(f"{name}: expected an aconfig package and flag declarations")
        for flag in names:
            if flag in flags[package[1]]:
                raise ValueError(f"{name}: duplicate flag {package[1]}.{flag}")
            flags[package[1]][flag] = name
    for package, declarations in sorted(flags.items()):
        code = [f"package {package};", "public final class Flags {", "    private Flags() {}"]
        for flag in sorted(declarations):
            accessor = re.sub(r"_([a-z0-9])", lambda m: m[1].upper(), flag)
            code += [f'    public static final String FLAG_{flag.upper()} = "{package}.{flag}";',
                     f"    public static boolean {accessor}() {{ return false; }}"]
        code += ["}", ""]
        relative = f"{package.replace('.', '/')}/Flags.java"
        file = stage_java(destination, relative, "\n".join(code).encode())
        yield file, {"path": relative, "generator": "aconfig",
                     "inputs": sorted(set(declarations.values())), "sha256": digest(file.read_bytes())}


def resource_flag_declarations(symbols, destination, program_sources):
    """Supply javac with the constants referenced by SDK 36 aapt2 annotations."""
    fields = defaultdict(set)
    for symbol in symbols:
        for package, field in SYMBOL_FLAG.findall(symbol.read_bytes()):
            fields[package.decode("ascii")].add(field.decode("ascii"))
    for package, names in sorted(fields.items()):
        relative = f"{package.replace('.', '/')}/Flags.java"
        if relative in program_sources:
            continue  # The Java profile already generates this package's aconfig API.
        code = [f"package {package};", "public final class Flags {", "    private Flags() {}"]
        for field in sorted(names):
            name = field.removeprefix("FLAG_").lower()
            code.append(f'    public static final String {field} = "{package}.{name}";')
        code += ["}", ""]
        file = stage_java(destination, relative, "\n".join(code).encode())
        yield file, {"path": relative, "generator": "aapt2_annotation_constants",
                     "kind": "compile_only", "sha256": digest(file.read_bytes())}


def javac(args, files, classes, classpath, *options, sourcepath=(), debug_info="source,lines", release=17):
    classes.mkdir()
    if files:
        sources = classes.with_suffix(".sources")
        sources.write_text("".join(json.dumps(str(file), ensure_ascii=False) + "\n"
                                   for file in sorted(files)), encoding="utf-8")
        run(args.javac, "--release", str(release), *options, "-encoding", "UTF-8", "-proc:none", "-implicit:none",
            f"-g:{debug_info}", "-XDstringConcat=inline", "-sourcepath", os.pathsep.join(map(str, sourcepath)),
            "-classpath", os.pathsep.join(map(str, classpath)), "-d", classes, "@" + str(sources))


def boot_fragment_source(name, upstream):
    qualified, members = BOOT_FRAGMENTS[name]
    package, outer = qualified.rsplit(".", 1)
    declarations = []
    for member in members:
        pattern = rb"^    public (?:enum|static (?:final )?class) " + member.encode() + rb"\b[^\n]*\{\n.*?^    \}"
        declaration = re.search(pattern, upstream, re.MULTILINE | re.DOTALL)
        if declaration is None:
            raise ValueError(f"{name}: missing {outer}.{member}")
        declarations.append(declaration[0])
    imports, api = BOOT_FRAGMENT_APIS.get(qualified, ("", ""))
    header = f"package {package};\n{imports}public abstract class {outer} {{\n{api}"
    return header.encode() + b"\n".join(declarations) + b"\n}\n"


def compatibility_source_path(args, stage, inputs, primary_sources):
    """Resolve guest host APIs without emitting their classes into the primary JAR."""
    manifest = COMPATIBILITY / "upstream.txt"
    inputs.add(manifest)
    selections = [entry for line in manifest.read_text(encoding="utf-8").splitlines()
                  if (entry := line.partition("#")[0].strip())]
    sources = {}
    for name in selections:
        if not name.startswith("@patch "):
            source = args.aosp_root / name
            inputs.add(source)
            sources[name] = source.read_bytes()
    for entry in selections:
        if entry.startswith("@patch "):
            patch = COMPATIBILITY / "patches" / entry.removeprefix("@patch ")
            inputs.add(patch)
            apply_patch(patch, sources)
    for relative in ("android/animation/LayoutTransition.java", "android/animation/StateListAnimator.java",
                     "android/content/ContentValues.java",
                     "android/os/Trace.java", "android/os/CancellationSignal.java",
                     "android/os/OperationCanceledException.java", "android/view/ViewTreeObserver.java",
                     "android/view/accessibility/AccessibilityNodeProvider.java"):
        name = f"frameworks/base/core/java/{relative}"
        if name not in primary_sources:
            stage_java(stage, relative, sources[name])
    return (stage,)


def jar_from_classes(path, *directories, exclude=()):
    entries = {}
    for classes in directories:
        for file in classes.rglob("*.class"):
            name = file.relative_to(classes).as_posix()
            if name in exclude:
                continue
            if name in entries:
                raise ValueError(f"{classes}: duplicate class {name}")
            entries[name] = file.read_bytes()
    if not entries:
        raise ValueError(f"{path}: javac produced no classes")
    write_jar(path, entries)


def compile_only_api(args, stage, inputs):
    entries = {}
    records = []
    with zipfile.ZipFile(args.android_jar) as sdk:
        for owner, (name, methods) in HIDDEN_METHODS.items():
            path = (args.sdk_sources / name.removeprefix("sdk/") if name.startswith("sdk/")
                    else args.aosp_root / name)
            data = path.read_bytes()
            inputs.add(path)
            for method, _, _ in methods:
                if not re.search(rb"\b" + method.encode() + rb"\s*\(", data):
                    raise ValueError(f"{path}: missing platform declaration for {method}")
            entry = owner + ".class"
            entries[entry] = sdk_declarations(sdk.read(entry), methods=methods)
            records.append({"path": name, "kind": "compile_api", "sha256": digest(data)})
    output = stage / "compile-only-api.jar"
    write_jar(output, entries)
    return output, records


def compile_only_platform_sources(args, stage, inputs):
    """Project SDK-hidden platform declarations used by framework source."""
    declarations = {
        "libcore/util/NativeAllocationRegistry.java": (
            "libcore/luni/src/main/java/libcore/util/NativeAllocationRegistry.java",
            ("public static native NativeAllocationRegistry createMalloced(ClassLoader loader, long freeFunction);",
             "public static native NativeAllocationRegistry createMalloced("
             "ClassLoader loader, long freeFunction, long size);",
             "public native Runnable registerNativeAllocation(Object object, long address);"),
        ),
        "android/os/SystemProperties.java": (
            "frameworks/base/core/java/android/os/SystemProperties.java",
            ("public static native String get(String key, String defaultValue);",),
        ),
        "android/view/InsetsState.java": (
            "frameworks/base/core/java/android/view/InsetsState.java",
            ("public native void scale(float factor);",),
        ),
        "android/view/InsetsSourceControl.java": (
            "frameworks/base/core/java/android/view/InsetsSourceControl.java",
            ("public native android.graphics.Insets getInsetsHint();",
             "public native void setInsetsHint(int left, int top, int right, int bottom);"),
        ),
    }
    for name, (upstream, members) in declarations.items():
        source = args.aosp_root / upstream
        data = source.read_bytes()
        inputs.add(source)
        for member in members:
            method = member.partition("(")[0].split()[-1]
            if not re.search(rb"\b" + method.encode() + rb"\s*\(", data):
                raise ValueError(f"{source}: missing platform declaration for {method}")
        path = PurePosixPath(name)
        package = ".".join(path.parent.parts)
        code = f"package {package};\npublic class {path.stem} {{\n"
        code += "".join(f"    {member}\n" for member in members)
        yield stage_java(stage, name, (code + "}\n").encode())


def vibrator_capabilities(args, stage, inputs):
    """Project the HAL bit constants, which javac inlines into the effect classes."""
    expected = VIBRATOR_AIDL_SHA256
    aidl = read_release_source(args, inputs, "hardware/interfaces", VIBRATOR_AIDL, expected)
    fields = re.findall(rb"^\s*const int (CAP_[A-Z0-9_]+) = (1 << \d+);", aidl, re.MULTILINE)
    if not fields:
        raise ValueError(f"{VIBRATOR_AIDL}: no vibrator capability declarations")
    code = b"package android.hardware.vibrator;\npublic interface IVibrator {\n"
    code += b"".join(b"    int " + name + b" = " + value + b";\n" for name, value in fields)
    path = stage_java(stage, "android/hardware/vibrator/IVibrator.java", code + b"}\n")
    record = {"path": "hardware/interfaces/" + VIBRATOR_AIDL, "kind": "compile_api", "sha256": expected}
    return path, record


def compressed_java_data(method, data):
    """Keep embedded data compact even after the guest inflates the DEX archive."""
    payload = gzip.compress(data, compresslevel=9, mtime=0)
    # D8 emits primitive array initializers as array-data payloads. Bound each
    # initializer so its javac bytecode fits in a single classfile method.
    chunks = [payload[offset:offset + 4096] for offset in range(0, len(payload), 4096)]
    if len(chunks) == 1:
        methods = [method]
        code = []
    else:
        methods = [f"{method}{index}" for index in range(len(chunks))]
        code = [f"    private static byte[] {method}() {{",
                f"        byte[] data = new byte[{len(payload)}];"]
        for index, (name, chunk) in enumerate(zip(methods, chunks)):
            code.append(f"        System.arraycopy({name}(), 0, data, {index * 4096}, {len(chunk)});")
        code.extend(("        return data;", "    }"))
    for name, chunk in zip(methods, chunks):
        code.extend((f"    private static byte[] {name}() {{", "        return new byte[] {"))
        for offset in range(0, len(chunk), 24):
            literals = (str(value if value < 128 else value - 256) for value in chunk[offset:offset + 24])
            code.append("            " + ", ".join(literals) + ",")
        code.extend(("        };", "    }"))
    return code


def pack_date_time_binary(path):
    """Compress the JDK resource emitted by GenerateDateTimeData."""
    source = path.read_text(encoding="utf-8")
    header, marker, body = source.partition("    static java.io.InputStream open() {")
    fragments = re.findall(r'^        data\.append\("([A-Za-z0-9+/=]+)"\);$', body, re.MULTILINE)
    if not marker or not fragments:
        raise ValueError(f"{path}: expected a generated date and time resource")
    data = base64.b64decode("".join(fragments), validate=True)
    code = [header.rstrip(),
            "    static java.io.InputStream open() throws java.io.IOException {",
            "        return new java.util.zip.GZIPInputStream(new java.io.ByteArrayInputStream(payload()));",
            "    }", *compressed_java_data("payload", data), "}", ""]
    path.write_text("\n".join(code), encoding="utf-8")


def mime_type_tables(args, stage, inputs):
    """Use the stock minimized MIME tables with the upstream parser."""
    project = "external/mime-support"
    debian = read_release_source(args, inputs, project, "mime.types", DEBIAN_MIME_TYPES_SHA256)
    tables = [("debian.mime.types", f"{project}/mime.types", debian)]
    for name in ("android.mime.types", "vendor.mime.types"):
        path = f"frameworks/base/mime/java-res/{name}"
        source = args.aosp_root / path
        if source.is_file():
            inputs.add(source)
            data = source.read_bytes()
        else:
            data = read_sparse_source(args, path, inputs, "frameworks/base", "frameworks/base/mime")
        tables.append((name, path, data))

    code = ["package android.content.type;", "import java.io.ByteArrayInputStream;",
            "import java.io.IOException;", "import java.io.InputStream;",
            "import java.io.UncheckedIOException;", "import java.util.zip.GZIPInputStream;",
            "final class EmbeddedMimeTypes {", "    static InputStream open(String name) {",
            "        byte[] data = switch (name) {"]
    payloads = []
    records = []
    for name, path, data in tables:
        rows = []
        for line in data.decode("ascii").splitlines():
            fields = line.partition("#")[0].split()
            if len(fields) > 1:
                if name == "vendor.mime.types":
                    fields = ["?" + field.removeprefix("?") for field in fields]
                rows.append(" ".join(fields) + "\n")
        method = name.partition(".")[0] + "Payload"
        code.append(f"            case {json.dumps(name)} -> {method}();")
        payloads.extend(compressed_java_data(method, "".join(rows).encode("ascii")))
        records.append({"path": path, "kind": "mime_data", "sha256": digest(data)})
    code.extend(("            default -> throw new IllegalArgumentException(name);", "        };",
                 "        try {",
                 "            return new GZIPInputStream(new ByteArrayInputStream(data));",
                 "        } catch (IOException invalidData) {",
                 "            throw new UncheckedIOException(invalidData);",
                 "        }", "    }", *payloads, "}", ""))
    path = stage_java(stage, "android/content/type/EmbeddedMimeTypes.java", "\n".join(code).encode())
    return path, records


def sdk_annotation_sources(args, names, inputs):
    """Resolve the SDK annotations shared by the two framework javac invocations."""
    for name in sorted(names):
        path = args.sdk_sources / name
        if not name.startswith(("android/annotation/", "android/compat/annotation/",
                                "android/ravenwood/annotation/", "com/android/internal/annotations/",
                                "dalvik/annotation/optimization/")) or path.suffix != ".java":
            raise ValueError(f"{PROFILE / 'sources.txt'}: expected a compile-only SDK annotation: {name}")
        inputs.add(path)
        yield path


def dex_entry_name(number):
    return "classes.dex" if number == 1 else f"classes{number}.dex"


def write_dex_archive(path, shards, compression=zipfile.ZIP_DEFLATED):
    with zipfile.ZipFile(path, "w") as archive:
        for number, data in enumerate(shards, 1):
            archive.writestr(zipfile.ZipInfo(dex_entry_name(number)), data,
                             compress_type=compression, compresslevel=9)


def dex_from_jar(args, stage, jar, output, classpath, *, min_api=26, compressed_archive=False,
                 artifact_name=None):
    out = stage / output
    out.mkdir()
    libraries = [arg for path in classpath for arg in ("--classpath", path)]
    run(args.d8, "--release", "--min-api", str(min_api), "--lib", args.android_jar,
        *libraries, "--output", out, jar)
    count = len(list(out.glob("*.dex")))
    names = [dex_entry_name(i) for i in range(1, count + 1)]
    if not count or any(not (out / name).is_file() for name in names):
        raise ValueError(f"{output}: expected consecutive classes*.dex from D8")
    artifact = stage / (artifact_name or output + ".dex")
    if count == 1 and not compressed_archive:
        (out / names[0]).replace(artifact)
    else:
        # The guest loads the ZIP entry and the inflated DEX into linear memory.
        compression = zipfile.ZIP_DEFLATED if compressed_archive else zipfile.ZIP_STORED
        write_dex_archive(artifact, ((out / name).read_bytes() for name in names), compression)
    return names


def dex_entries(path):
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as archive:
            for name in archive.namelist():
                yield archive.read(name)
    else:
        yield path.read_bytes()


def audit_dex_files(stage, dex_files):
    counts = {}
    seen = set()
    shards = {}
    for artifact, names in dex_files.items():
        shards[artifact] = []
        for name, dex in zip(names, dex_entries(stage / artifact), strict=True):
            profile = dex_profile(dex, set(), set())
            method_ids, _, classes = struct.unpack_from("<3I", dex, 88)
            type_ids, = struct.unpack_from("<I", dex, 64)
            if method_ids > 1 << 16 or type_ids > 0xffff:
                raise ValueError(f"{artifact}!{name}: {method_ids} method IDs or {type_ids} type IDs "
                                 "exceed the DEX limit")
            shards[artifact].append({"entry": name, "method_ids": method_ids, "type_ids": type_ids,
                                     "class_definitions": classes, "size_bytes": len(dex)})
            for line in profile.splitlines():
                if line.startswith("L"):
                    descriptor, methods, _ = line.split()
                    if descriptor in seen:
                        raise ValueError(f"{artifact}!{name}: duplicate DEX class {descriptor}")
                    seen.add(descriptor)
                    counts[descriptor[1:-1].replace("/", ".")] = int(methods)
    return {name: counts.get(name) for name in METHODS_TO_AUDIT}, shards


def build(args, stage):
    manifest = PROFILE / "sources.txt"
    inputs = {Path(__file__).resolve(), HERE / "build_pm_dex.py",
              manifest, PROFILE, args.javac, args.android_jar, args.d8, args.aapt2}
    groups = profile_sources(args.aosp_root, inputs, manifest)
    toolchain = {"android_jar": args.android_jar, "javac": args.javac, "d8": args.d8,
                 "aapt2": args.aapt2}
    d8_jar = args.d8.parent / "lib/d8.jar"
    if d8_jar.is_file():
        inputs.add(d8_jar)
        toolchain["d8_jar"] = d8_jar

    java = {}
    for group in PROGRAM_GROUPS:
        for name in groups[group]:
            if not name.startswith(UPSTREAM_JAVA_PROJECTS) or not name.endswith(".java"):
                raise ValueError(f"{manifest}: expected an upstream Java file in [{group}]: {name}")
            java[name] = read_upstream_java(args, name, inputs)
    originals = {name: digest(data) for name, data in java.items()}
    patches = {}
    for name in groups["patches"]:
        if name.startswith("compatibility/"):
            path = COMPATIBILITY / "patches" / name.removeprefix("compatibility/")
        else:
            path = PROFILE / name
        if path.suffix != ".patch" or path.parent not in (
                PROFILE, PROFILE / "patches", COMPATIBILITY / "patches"):
            raise ValueError(f"{manifest}: expected a patch in the framework profile: {name}")
        inputs.add(path)
        patches[path.name] = apply_patch(path, java)
    records = []
    staged = defaultdict(list)
    java_base = stage / "java-base"
    java_xml = stage / "java-xml"
    boot_fragments = stage / "boot-fragments"
    for group in PROGRAM_GROUPS:
        for name in sorted(groups[group]):
            data = java[name]
            if name in BOOT_FRAGMENTS:
                data = boot_fragment_source(name, data)
                outer, _ = BOOT_FRAGMENTS[name]
                staged["boot-fragments"].append(stage_java(boot_fragments, outer.replace(".", "/") + ".java", data))
            elif group == "java-base":
                staged[group].append(stage_java(java_base, java_base_path(name), data))
            elif group == "java-xml":
                staged[group].append(stage_java(java_xml, Path(name).relative_to(LIBCORE_LUNI), data))
            else:
                staged[group].append(stage_java(stage / "upstream", name, data))
            applied = {patch: stat["files"][name] for patch, stat in patches.items()
                       if name in stat["files"]}
            target = "services" if group == "services" else "framework"
            record = {"path": name, "target": target, "kind": "patched" if applied else "verbatim",
                      "sha256": originals[name], "compiled_sha256": digest(data),
                      "patches": applied, "added": sum(p["added"] for p in applied.values()),
                      "removed": sum(p["removed"] for p in applied.values())}
            if name in BOOT_FRAGMENTS:
                outer, members = BOOT_FRAGMENTS[name]
                record.update(kind="source_fragment", emitted_classes=[f"{outer}${member}" for member in members])
            records.append(record)

    aconfig = {}
    for name in sorted(groups["aconfig"]):
        path = args.aosp_root / name
        if not name.startswith(("frameworks/base/", "libcore/", MEDIA_PROVIDER_PROJECT + "/")) or path.suffix != ".aconfig":
            raise ValueError(f"{manifest}: expected an upstream aconfig file: {name}")
        inputs.add(path)
        aconfig[name] = path.read_bytes()
    symbols, resources, resource_flags = build_resources(args, stage, inputs)
    staged["framework"].extend(symbols)
    generated = [{"path": file.relative_to(stage / "resource-symbols").as_posix(),
                  "generator": "aapt2", "sha256": digest(file.read_bytes())}
                 for file in symbols]
    program_flags = set()
    for file, record in generate_flags(aconfig, stage / "generated"):
        staged["framework"].append(file)
        generated.append(record)
        program_flags.add(record["path"])
    if "frameworks/base/mime/java/android/content/type/DefaultMimeMapFactory.java" in java:
        file, mime_records = mime_type_tables(args, stage / "generated", inputs)
        staged["framework"].append(file)
        records.extend(mime_records)
        generated.append({"path": file.relative_to(stage / "generated").as_posix(),
                          "generator": "mime_type_tables", "sha256": digest(file.read_bytes())})

    if groups["aidl"]:
        framework_aidl = args.android_jar.with_name("framework.aidl")
        toolchain.update(aidl=args.aidl, framework_aidl=framework_aidl)
        inputs.update((args.aidl, framework_aidl))
        aidl_out = stage / "aidl"
        aidl_out.mkdir()
        aidl_inputs = stage / "aidl-inputs"
        aidl_files = {}
        for name in sorted(groups["aidl"]):
            path = args.aosp_root / name
            project = next((project for project in AIDL_PROJECTS if name.startswith(project + "/")), None)
            if project is None or path.suffix != ".aidl":
                raise ValueError(f"{manifest}: expected an upstream AIDL file: {name}")
            if path.is_file():
                inputs.add(path)
                data = path.read_bytes()
            else:
                data = read_sparse_source(args, name, inputs, project, AIDL_PROJECTS[project])
            package = re.search(rb"^package\s+([\w.]+)\s*;", data, re.MULTILINE)
            if not package:
                raise ValueError(f"{path}: missing AIDL package")
            relative = f"{package[1].decode().replace('.', '/')}/{path.stem}.java"
            # An unstructured parcelable is an import of a Java class compiled
            # from source. Stage its declaration so AIDL can resolve the type.
            declaration = re.search(rb"^\s*parcelable\s+\w+\s*;", data, re.MULTILINE)
            file = None if declaration else aidl_out / relative
            source = stage_java(aidl_inputs, Path(relative).with_suffix(".aidl"), data)
            aidl_files[source] = (file, name, data)
        run(args.aidl, "--lang=java", "--min_sdk_version=26", "--omit_invocation",
            f"--out={aidl_out}", f"-I{aidl_inputs}", f"-p{framework_aidl}",
            *(source for source, (file, _, _) in aidl_files.items() if file is not None))
        source_prefix = (str(aidl_inputs) + os.sep).encode()
        for file, name, data in aidl_files.values():
            if file is not None:
                # Keep AIDL source positions relative to the input tree in generated annotations.
                generated_data = file.read_bytes().replace(source_prefix, b"")
                file.write_bytes(generated_data)
                staged["framework"].append(file)
                generated.append({"path": file.relative_to(aidl_out).as_posix(), "generator": "aidl",
                                  "inputs": sorted(groups["aidl"]), "sha256": digest(generated_data)})
            records.append({"path": name, "kind": "aidl", "sha256": digest(data)})

    annotation_files = list(sdk_annotation_sources(args, groups["annotations"], inputs))
    sdk_sources = [{"path": path.relative_to(args.sdk_sources).as_posix(),
                    "sha256": digest(path.read_bytes())} for path in annotation_files]
    annotations = stage / "annotations"
    for file, record in resource_flag_declarations(symbols, stage / "resource-annotations", program_flags):
        annotation_files.append(file)
        generated.append(record)
    annotation_files.extend(compile_only_platform_sources(args, stage / "platform-api", inputs))
    if "frameworks/base/core/java/android/os/VibrationEffect.java" in java:
        path, record = vibrator_capabilities(args, stage / "platform-api", inputs)
        annotation_files.append(path)
        records.append(record)
    thread_context = COMPATIBILITY / "boot_api/org/wasmandroid/ui/ThreadContext.java"
    annotation_files.append(thread_context)
    inputs.add(thread_context)
    annotation_files.append(stage_java(stage / "platform-api",
        "com/google/errorprone/annotations/CompileTimeConstant.java",
        b"package com.google.errorprone.annotations;\npublic @interface CompileTimeConstant {}\n"))
    javac(args, annotation_files, annotations, [args.android_jar])
    framework = stage / "framework-classes"
    core_library = stage / "java-base-classes"
    xml_library = stage / "java-xml-classes"
    services = stage / "services-classes"
    api, api_records = compile_only_api(args, stage, inputs)
    records.extend(api_records)
    sdk_classpath = [annotations, api, args.android_jar]
    sdk_runtime_sources = []
    for name in sorted(groups["sdk-support"]):
        path = args.sdk_sources / name
        if path.suffix != ".java":
            raise ValueError(f"{manifest}: expected an SDK support source: {name}")
        inputs.add(path)
        staged["framework"].append(path)
        sdk_runtime_sources.append({"path": name, "sha256": digest(path.read_bytes())})
    runtime_sources = []
    for name in sorted(groups["runtime-support"]):
        path = COMPATIBILITY / "java" / name
        if path.suffix != ".java":
            raise ValueError(f"{manifest}: expected a runtime support source: {name}")
        inputs.add(path)
        staged["framework"].append(path)
        runtime_sources.append({"path": path.relative_to(REPO).as_posix(), "sha256": digest(path.read_bytes())})
    guest_api = compatibility_source_path(args, stage / "compatibility-api", inputs, java)
    # Omit debug tables from the eagerly loaded DEX. Interpreter errors still
    # record the method and DEX PC.
    javac(args, staged["framework"], framework, sdk_classpath, "-Xprefer:source",
          sourcepath=guest_api, debug_info="none")
    thread_api = "org/wasmandroid/ui/ThreadContext"
    boot_thread_context = stage_java(java_base, thread_api + ".java", thread_context.read_bytes())
    if (JAVA_BASE / "java/text/DecimalFormat.java").as_posix() in java:
        number_data = COMPATIBILITY / "GenerateNumberFormatData.java"
        java_launcher = args.javac.with_name("java")
        inputs.update((number_data, java_launcher))
        toolchain["java"] = java_launcher
        number_sources = java_base
        run(java_launcher, "-Djava.locale.providers=CLDR", number_data, number_sources)
        for relative in ("java/text/NumberFormatLocaleData.java", "java/util/CurrencyLocaleData.java"):
            file = number_sources / relative
            staged["java-base"].append(file)
            generated.append({"path": file.relative_to(number_sources).as_posix(),
                              "generator": "cldr_number_data", "sha256": digest(file.read_bytes())})
    if (JAVA_BASE / "java/time/zone/IcuZoneRulesProvider.java").as_posix() in java:
        date_data = COMPATIBILITY / "GenerateDateTimeData.java"
        java_launcher = args.javac.with_name("java")
        inputs.update((date_data, java_launcher))
        toolchain["java"] = java_launcher
        run(java_launcher, "-Djava.locale.providers=CLDR", date_data, java_base)
        for relative in ("sun/util/locale/provider/DateTimeLocaleData.java", "java/time/zone/EmbeddedTzdb.java",
                         "java/time/chrono/EmbeddedHijrahConfig.java"):
            file = java_base / relative
            if file.name != "DateTimeLocaleData.java":
                pack_date_time_binary(file)
            staged["java-base"].append(file)
            generated.append({"path": relative, "generator": "jdk_date_time_data", "sha256": digest(file.read_bytes())})
    provider_dir = COMPATIBILITY / "provider"
    for path in sorted(provider_dir.rglob("*.java")):
        inputs.add(path)
        name = path.relative_to(provider_dir)
        data = path.read_bytes()
        staged["java-base"].append(stage_java(java_base, name, data))
        runtime_sources.append({"path": path.relative_to(REPO).as_posix(), "sha256": digest(data)})
    java_base_inputs = os.pathsep.join(map(str, (java_base, annotations, framework)))
    javac(args, [*staged["java-base"], boot_thread_context], core_library, sdk_classpath,
          "--patch-module", f"java.base={java_base_inputs}", debug_info="none")
    (core_library / (thread_api + ".class")).unlink()
    if staged["boot-fragments"]:
        # Keep the enclosing classes in the VM boot namespace. Java 8 classfiles
        # do not require D8 to read them as nestmates.
        # Compile the fragments independently so an enclosing-class shell does
        # not shadow the JDK API for another fragment.
        for name, (outer, members) in BOOT_FRAGMENTS.items():
            if name not in java:
                continue
            relative = outer.replace(".", "/")
            classes = stage / f"boot-fragment-{outer.replace('.', '-')}"
            javac(args, [boot_fragments / (relative + ".java")], classes, [core_library],
                  debug_info="none", release=8)
            for member in members:
                nested = f"{relative}${member}.class"
                (core_library / nested).parent.mkdir(parents=True, exist_ok=True)
                (classes / nested).replace(core_library / nested)
    java_xml_inputs = os.pathsep.join(map(str, (java_xml, annotations, framework)))
    javac(args, staged["java-xml"], xml_library, sdk_classpath,
          "--patch-module", f"java.xml={java_xml_inputs}", debug_info="none")
    javac(args, staged["services"], services, [framework, *sdk_classpath])
    framework_jar = stage / FRAMEWORK_JAR
    services_jar = stage / SERVICES_JAR
    jar_from_classes(framework_jar, framework, core_library, xml_library)
    jar_from_classes(services_jar, services)
    # Javac inlines these hidden scalar resource constants. Keep them in the
    # compiler JAR and resolve resource names from framework-res.apk at runtime.
    # R.styleable's arrays and every public android.R class remain in the DEX.
    compile_only_symbols = {
        f"com/android/internal/R${kind}.class"
        for kind in ("attr", "bool", "color", "drawable", "string", "style")
    }
    framework_program = stage / "framework-program.jar"
    framework_symbols = stage / "framework-symbols.jar"
    jar_from_classes(framework_program, framework, core_library, xml_library, exclude=compile_only_symbols)
    write_jar(framework_symbols, {name: (framework / name).read_bytes() for name in compile_only_symbols})
    dex_files = {
        # D8's API 26 return-type backport rewrites javac's NIO bridges to call
        # themselves. Keep both original and covariant signatures in the framework.
        FRAMEWORK_ARCHIVE: dex_from_jar(args, stage, framework_program, Path(FRAMEWORK_ARCHIVE).stem,
                                        [framework_symbols], min_api=29, compressed_archive=True,
                                        artifact_name=FRAMEWORK_ARCHIVE),
        SERVICES_DEX: dex_from_jar(args, stage, services_jar, Path(SERVICES_DEX).stem, [framework_jar]),
    }
    defined_methods, shards = audit_dex_files(stage, dex_files)
    shutil.copyfile(stage / FRAMEWORK_ARCHIVE, stage / FRAMEWORK_DEX)
    dex_files[FRAMEWORK_DEX] = dex_files[FRAMEWORK_ARCHIVE]

    records.extend({"path": name, "kind": "aconfig", "sha256": digest(data)}
                   for name, data in aconfig.items())
    stats = {kind: sum(item["kind"] == kind for item in records)
             for kind in ("verbatim", "patched", "source_fragment", "aidl", "aconfig", "compile_api", "mime_data")}
    stats.update(added=sum(p["added"] for p in patches.values()),
                 removed=sum(p["removed"] for p in patches.values()),
                 framework_base_java=sum(name.startswith("frameworks/base/")
                                         for name in groups["framework"]),
                 connectivity_java=sum(name.startswith(CONNECTIVITY_PROJECT + "/") for name in java),
                 apache_http_java=sum(name.startswith(APACHE_HTTP_PROJECT + "/") for name in java),
                 media_provider_java=sum(name.startswith(MEDIA_PROVIDER_PROJECT + "/") for name in java))
    report = {"format_version": 1, "upstream_tag": "android-17.0.0_r1",
              "upstream_files": sorted(records, key=lambda item: item["path"]),
              "upstream_resources": resources, "disabled_resource_flags": resource_flags,
              "defined_methods": defined_methods, "dex_files": dex_files, "dex_shards": shards,
              "patches": patches, "stats": stats, "generated": generated,
              "compile_only_resource_symbols": sorted(compile_only_symbols),
              "sdk_compile_only_annotations": sdk_sources,
              "sdk_runtime_interfaces": [],
              "sdk_runtime_sources": sdk_runtime_sources,
              "runtime_sources": runtime_sources,
              "toolchain_sha256": {name: digest(path.read_bytes()) for name, path in toolchain.items()},
              "artifacts": {name: digest((stage / name).read_bytes())
                            for name in outputs(args) if name != PROVENANCE}}
    (stage / PROVENANCE).write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return inputs, stats


def outputs(args):
    if args.services_classes_jar:
        return (*ARTIFACTS[:-1], SERVICES_JAR, PROVENANCE)
    return ARTIFACTS


def main():
    home_sdk = Path.home() / ("Library/Android/sdk" if sys.platform == "darwin" else "Android/Sdk")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aosp-root", type=Path, default=REPO / "third_party/aosp17")
    parser.add_argument("--out-dir", type=Path, required=True)
    parser.add_argument("--android-sdk", type=Path,
                        default=os.environ.get("ANDROID_SDK_ROOT") or os.environ.get("ANDROID_HOME") or home_sdk)
    parser.add_argument("--javac", type=Path, default=Path("/usr/bin/javac"))
    parser.add_argument("--d8", type=Path)
    parser.add_argument("--aidl", type=Path)
    parser.add_argument("--aapt2", type=Path)
    parser.add_argument("--android-jar", type=Path)
    parser.add_argument("--sdk-sources", type=Path)
    parser.add_argument("--services-classes-jar", action="store_true",
                        help="also emit the service javac classpath for downstream tests")
    parser.add_argument("--depfile", type=Path)
    parser.add_argument("--check", action="store_true", help="rebuild and compare every requested output")
    args = parser.parse_args()
    build_tools = args.android_sdk / "build-tools/36.0.0"
    args.d8 = args.d8 or build_tools / "d8"
    args.aidl = args.aidl or build_tools / "aidl"
    args.aapt2 = args.aapt2 or build_tools / "aapt2"
    args.android_jar = args.android_jar or args.android_sdk / "platforms/android-36/android.jar"
    args.sdk_sources = args.sdk_sources or args.android_sdk / "sources/android-36"
    args.aosp_root = args.aosp_root.absolute()
    args.out_dir = args.out_dir.resolve()
    if any(path and path.resolve().is_relative_to(args.aosp_root.resolve())
           for path in (args.out_dir, args.depfile)):
        parser.error("build outputs must be outside the read-only AOSP tree")
    if args.check and args.depfile:
        parser.error("--check and --depfile are mutually exclusive")
    try:
        if not args.check:
            args.out_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".upstream-framework-", dir=args.out_dir) as work:
            stage = Path(work)
            inputs, stats = build(args, stage)
            for name in outputs(args):
                output = args.out_dir / name
                if args.check:
                    if (stage / name).read_bytes() != output.read_bytes():
                        raise ValueError(f"reproducibility check failed for {output}")
                else:
                    (stage / name).replace(output)
            if args.depfile:
                args.depfile.parent.mkdir(parents=True, exist_ok=True)
                write_depfile(args.depfile, args.out_dir / FRAMEWORK_DEX, inputs)
        verb = "Verified" if args.check else "Built"
        print(f"{verb} framework and services DEX in {args.out_dir} "
              f"({stats['framework_base_java']} frameworks/base Java files in the framework archive, "
              f"{stats['verbatim']} verbatim, {stats['patched']} patched, "
              f"+{stats['added']}/-{stats['removed']} lines)")
    except (OSError, ValueError, subprocess.SubprocessError, zipfile.BadZipFile) as error:
        parser.exit(1, f"{parser.prog}: {error}\n")


if __name__ == "__main__":
    main()
