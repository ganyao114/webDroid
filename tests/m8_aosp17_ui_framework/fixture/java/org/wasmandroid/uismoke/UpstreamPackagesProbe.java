package org.wasmandroid.uismoke;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.ActivityOptions;
import android.app.AppOpsManager;
import android.app.ApplicationStartInfo;
import android.app.AsyncNotedAppOp;
import android.app.ComponentCaller;
import android.app.DatePickerDialog;
import android.app.Instrumentation;
import android.app.PendingIntent;
import android.app.PictureInPictureUiState;
import android.app.RemoteAction;
import android.app.SharedElementCallback;
import android.app.SyncNotedAppOp;
import android.app.TaskStackBuilder;
import android.app.job.JobInfo;
import android.accounts.NetworkErrorException;
import android.animation.ValueAnimator;
import android.accessibilityservice.AccessibilityServiceInfo;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.le.ScanFilter;
import android.bluetooth.le.ScanRecord;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.AttributionSource;
import android.content.ComponentName;
import android.content.ContentProvider;
import android.content.ContentProviderClient;
import android.content.ContentProviderOperation;
import android.content.ContentProviderResult;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.OperationApplicationException;
import android.content.UriPermission;
import android.content.pm.ConfigurationInfo;
import android.content.pm.FeatureInfo;
import android.content.pm.PackageManager;
import android.content.pm.PermissionInfo;
import android.content.pm.ShortcutInfo;
import android.database.Cursor;
import android.database.CrossProcessCursorWrapper;
import android.database.CursorWindow;
import android.database.MatrixCursor;
import android.database.MergeCursor;
import android.database.sqlite.SQLiteDatabase;
import android.database.sqlite.SQLiteCursor;
import android.database.sqlite.SQLiteQueryBuilder;
import android.database.sqlite.SQLiteTransactionListener;
import android.graphics.Bitmap;
import android.graphics.BitmapRegionDecoder;
import android.graphics.Canvas;
import android.graphics.ImageDecoder;
import android.graphics.ImageFormat;
import android.graphics.Movie;
import android.graphics.ColorMatrix;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.graphics.drawable.Icon;
import android.hardware.GeomagneticField;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureFailure;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.impl.CameraMetadataNative;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfiguration;
import android.hardware.camera2.params.StreamConfigurationDuration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.hardware.fingerprint.FingerprintManager;
import android.hardware.input.InputManager;
import android.hardware.usb.IUsbSerialReader;
import android.hardware.usb.UsbAccessory;
import android.hardware.usb.UsbConfiguration;
import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbEndpoint;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;
import android.hardware.usb.UsbRequest;
import android.icu.util.ULocale;
import android.location.Address;
import android.media.CamcorderProfile;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.media.ExifInterface;
import android.media.ImageReader;
import android.media.MediaDataSource;
import android.media.MediaDescrambler;
import android.media.MediaDescription;
import android.media.MediaCasException;
import android.media.MediaExtractor;
import android.media.MediaActionSound;
import android.media.MediaFormat;
import android.media.MediaMetadataRetriever;
import android.media.MediaMuxer;
import android.media.MediaPlayer;
import android.media.MediaRecorder;
import android.media.MediaScannerConnection;
import android.media.RingtoneManager;
import android.media.SoundPool;
import android.media.audiofx.AcousticEchoCanceler;
import android.media.audiofx.AudioEffect;
import android.media.audiofx.NoiseSuppressor;
import android.media.browse.MediaBrowser;
import android.media.projection.MediaProjectionManager;
import android.media.session.MediaSessionManager;
import android.net.DhcpInfo;
import android.net.SSLCertificateSocketFactory;
import android.net.Uri;
import android.net.http.SslCertificate;
import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import android.net.wifi.WifiInfo;
import android.nfc.NdefMessage;
import android.nfc.NdefRecord;
import android.nfc.NfcAdapter;
import android.nfc.Tag;
import android.nfc.tech.Ndef;
import android.nfc.tech.TagTechnology;
import android.os.Bundle;
import android.os.Binder;
import android.os.CancellationSignal;
import android.os.DeadObjectException;
import android.os.DropBoxManager;
import android.os.Parcel;
import android.os.Handler;
import android.os.Message;
import android.os.ParcelFileDescriptor;
import android.os.ParcelUuid;
import android.os.Parcelable;
import android.os.PersistableBundle;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.os.SharedMemory;
import android.os.TransactionTooLargeException;
import android.os.VibrationEffect;
import android.os.VibratorManager;
import android.os.WorkSource;
import android.os.health.TimerStat;
import android.opengl.EGL14;
import android.opengl.EGLExt;
import android.preference.CheckBoxPreference;
import android.preference.PreferenceManager;
import android.preference.PreferenceScreen;
import android.provider.ContactsContract;
import android.provider.DocumentsContract;
import android.provider.Telephony;
import android.renderscript.Allocation;
import android.renderscript.Element;
import android.renderscript.RenderScript;
import android.renderscript.ScriptIntrinsicBlur;
import android.security.NetworkSecurityPolicy;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;
import android.system.ErrnoException;
import android.system.OsConstants;
import android.telephony.CellIdentityLte;
import android.telephony.CellInfo;
import android.telephony.CellInfoLte;
import android.telephony.PhoneNumberUtils;
import android.telephony.PhoneStateListener;
import android.telephony.ServiceState;
import android.telephony.SignalStrength;
import android.telephony.SubscriptionInfo;
import android.telephony.SubscriptionManager;
import android.telephony.TelephonyCallback;
import android.telephony.TelephonyManager;
import android.transition.AutoTransition;
import android.util.JsonReader;
import android.util.JsonToken;
import android.util.JsonWriter;
import android.util.Range;
import android.util.Size;
import android.util.StringBuilderPrinter;
import android.view.ContextThemeWrapper;
import android.view.DragAndDropPermissions;
import android.view.DragEvent;
import android.view.InputDevice;
import android.view.textservice.SpellCheckerSession;
import android.view.textservice.TextServicesManager;
import android.webkit.WebSettings;
import android.webkit.WebViewFactory;
import android.webkit.WebViewFactoryProvider;
import android.view.LayoutInflater;
import android.view.SearchEvent;
import android.view.View;
import android.view.SurfaceControl;
import android.view.ViewAnimationUtils;
import android.view.inputmethod.InputMethodInfo;
import android.view.inputmethod.InputMethodSubtype;
import android.view.textclassifier.TextSelection;
import android.webkit.CookieSyncManager;
import android.webkit.MimeTypeMap;
import android.webkit.RenderProcessGoneDetail;
import android.webkit.SafeBrowsingResponse;
import android.webkit.WebMessage;
import android.widget.Magnifier;
import android.widget.FrameLayout;

import dalvik.system.DelegateLastClassLoader;
import dalvik.system.DexClassLoader;
import dalvik.system.DexFile;
import org.xmlpull.v1.XmlPullParser;
import org.xmlpull.v1.XmlPullParserFactory;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.ObjectInputStream;
import java.io.ObjectOutputStream;
import java.io.StringReader;
import java.io.StringWriter;
import java.math.BigDecimal;
import java.net.CookieManager;
import java.net.InetSocketAddress;
import java.net.Proxy;
import java.net.URI;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.nio.IntBuffer;
import java.nio.channels.ClosedChannelException;
import java.nio.channels.FileLockInterruptionException;
import java.nio.channels.OverlappingFileLockException;
import java.nio.channels.SocketChannel;
import java.nio.file.CopyOption;
import java.nio.file.LinkOption;
import java.nio.file.OpenOption;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.text.AttributedCharacterIterator;
import java.text.AttributedString;
import java.text.Bidi;
import java.text.ChoiceFormat;
import java.text.DateFormatSymbols;
import java.text.DecimalFormat;
import java.text.DecimalFormatSymbols;
import java.text.FieldPosition;
import java.text.NumberFormat;
import java.text.ParsePosition;
import java.security.KeyFactory;
import java.security.Signature;
import java.security.interfaces.RSAPrivateCrtKey;
import java.security.interfaces.RSAPublicKey;
import java.security.spec.PKCS8EncodedKeySpec;
import java.security.spec.RSAPublicKeySpec;
import java.security.spec.X509EncodedKeySpec;
import java.time.Clock;
import java.time.Duration;
import java.time.Instant;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.time.chrono.HijrahDate;
import java.time.format.DateTimeFormatter;
import java.time.format.FormatStyle;
import java.time.temporal.WeekFields;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Base64;
import java.util.BitSet;
import java.util.Collections;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Stack;
import java.util.UUID;
import java.util.jar.Attributes;
import java.util.jar.JarEntry;
import java.util.jar.JarFile;
import java.util.jar.JarInputStream;
import java.util.jar.JarOutputStream;
import java.util.jar.Manifest;
import java.util.zip.Adler32;
import java.util.zip.CRC32C;
import java.util.zip.CheckedInputStream;
import java.util.zip.CheckedOutputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;
import javax.crypto.Mac;
import javax.crypto.spec.SecretKeySpec;

final class UpstreamPackagesProbe {
    private UpstreamPackagesProbe() {}

    private static void check(boolean condition, String operation) {
        if (!condition) throw new IllegalStateException(operation);
    }

    static void verifyLibcore() throws Exception {
        verifyDecimalFormats();
        verifyIcuBridges();
        verifyZip();
        verifySecurity();
        verifyNetworking();
        verifyDateTimeAndText();
        verifySocketChannel();
        Stack<String> stack = new Stack<>();
        stack.push("first");
        stack.push("second");
        check(stack.search("first") == 2 && "second".equals(stack.pop())
                && "first".equals(stack.peek()), "AOSP Stack retains insertion order");
        BitSet bits = new BitSet();
        bits.set(129);
        check(bits.cardinality() == 1 && bits.nextSetBit(0) == 129, "BitSet grows for a distant bit");

        ByteBuffer bytes = ByteBuffer.allocate(24).order(ByteOrder.LITTLE_ENDIAN);
        bytes.position(4);
        IntBuffer ints = bytes.asIntBuffer();
        ints.put(0x01020304).put(700);
        check(bytes.getInt(4) == 0x01020304 && bytes.get(4) == 4, "IntBuffer shares storage and byte order");
        ints.flip();
        ints.get();
        ints.compact();
        check(ints.position() == 1 && ints.get(0) == 700 && bytes.position() == 4,
                "IntBuffer compacts its view without changing the byte buffer position");
        FloatBuffer floats = FloatBuffer.wrap(new float[] {1.5f, 2.5f});
        check(floats.asReadOnlyBuffer().get(1) == 2.5f, "FloatBuffer keeps array values in read-only views");

        ChoiceFormat choices = new ChoiceFormat(new double[] {0, 1, 2}, new String[] {"none", "one", "many"});
        check("many".equals(choices.format(3)), "NumberFormat formats through an upstream ChoiceFormat");
        AttributedCharacterIterator attributed = new AttributedString("text").getIterator();
        check(attributed.first() == 't' && attributed.last() == 't', "AttributedString supplies an iterator");

        ByteArrayOutputStream data = new ByteArrayOutputStream();
        try (ObjectOutputStream out = new ObjectOutputStream(data)) {
            out.writeInt(2026);
            out.writeUTF("framework");
            out.writeObject("string object");
        }
        try (ObjectInputStream in = new ObjectInputStream(new ByteArrayInputStream(data.toByteArray()))) {
            check(in.readInt() == 2026 && "framework".equals(in.readUTF()), "Object streams preserve block data");
            check("string object".equals(in.readObject()), "Object streams preserve serialized strings");
        }

        XmlPullParser parser = XmlPullParserFactory.newInstance().newPullParser();
        parser.setInput(new StringReader("<event value='ready'/>"));
        check(parser.nextTag() == XmlPullParser.START_TAG && "event".equals(parser.getName())
                && "ready".equals(parser.getAttributeValue(null, "value")), "XML pull factory uses the upstream parser");
        check("RUNNABLE".equals(Thread.State.RUNNABLE.name()), "Thread.State resolves beside the boot Thread");
    }

    static void verifyEmbeddedHardwareContracts(Activity activity) throws Exception {
        verifyCameraContracts(activity);
        verifyTelephonyContracts(activity);
        verifyBluetoothContracts(activity);
        verifyUsbContracts(activity);
        verifyStandaloneContracts(activity);
    }

    private static <T extends Parcelable> T roundTrip(T value, Parcelable.Creator<T> creator) {
        Parcel parcel = Parcel.obtain();
        try {
            value.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            return creator.createFromParcel(parcel);
        } finally {
            parcel.recycle();
        }
    }

    private static void verifyCameraContracts(Activity activity) throws Exception {
        CameraManager camera = activity.getSystemService(CameraManager.class);
        check(camera == activity.getSystemService(Context.CAMERA_SERVICE)
                && camera.getCameraIdList().length == 0 && camera.getConcurrentCameraIds().isEmpty(),
                "CameraManager reports the embedded device's empty camera catalog");
        try {
            camera.getCameraCharacteristics("absent");
            throw new IllegalStateException("Unknown camera accepted");
        } catch (IllegalArgumentException expected) {}

        try {
            camera.openCamera("absent", Runnable::run, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice device) {
                    throw new IllegalStateException("Unavailable camera reported open");
                }
                @Override public void onDisconnected(CameraDevice device) {}
                @Override public void onError(CameraDevice device, int error) {}
            });
            throw new IllegalStateException("Unknown camera opened");
        } catch (IllegalArgumentException expected) {}

        Size size = new Size(640, 480);
        StreamConfigurationMap streams = new StreamConfigurationMap(
                new StreamConfiguration[] {new StreamConfiguration(ImageFormat.PRIVATE, 640, 480, false)},
                new StreamConfigurationDuration[] {
                    new StreamConfigurationDuration(ImageFormat.PRIVATE, 640, 480, 33_333_333L)},
                new StreamConfigurationDuration[0],
                null, null, null, // Depth
                null, null, null, // Dynamic depth
                null, null, null, // HEIC
                null, null, null, // JPEG/R
                null, null, null, // HEIC Ultra HDR
                null, null, false, true);
        CameraCharacteristics characteristics = new CameraCharacteristics.Builder()
                .set(CameraCharacteristics.SENSOR_ORIENTATION, 90)
                .set(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP, streams)
                .setAvailableCaptureRequestKeys(List.of(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE))
                .build();
        check(characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION) == 90
                && characteristics.getKeys().contains(CameraCharacteristics.SENSOR_ORIENTATION)
                && characteristics.getAvailableCaptureRequestKeys()
                    .contains(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE)
                && characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
                    .getOutputSizes(SurfaceTexture.class)[0].equals(size)
                && streams.getOutputMinFrameDuration(ImageFormat.PRIVATE, size) == 33_333_333L,
                "Camera characteristics expose typed metadata and stream timing");

        CaptureRequest.Builder builder = new CaptureRequest.Builder(
                new CameraMetadataNative(), false, -1, "logical", null);
        Range<Integer> fps = new Range<>(15, 30);
        builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fps);
        builder.setTag("preview");
        CaptureRequest request = builder.build();
        builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(30, 60));
        CaptureRequest decoded = roundTrip(request, CaptureRequest.CREATOR);
        check(fps.equals(decoded.get(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE))
                && "preview".equals(request.getTag()) && decoded.getTag() == null
                && decoded.getKeys().contains(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE),
                "CaptureRequest snapshots settings, parcels typed values, and keeps application tags local");

        OutputConfiguration output = new OutputConfiguration(size, SurfaceTexture.class);
        output.enableSurfaceSharing();
        output.setMirrorMode(OutputConfiguration.MIRROR_MODE_H);
        SessionConfiguration session = new SessionConfiguration(SessionConfiguration.SESSION_REGULAR,
                List.of(output), Runnable::run, new CameraCaptureSession.StateCallback() {
                    @Override public void onConfigured(CameraCaptureSession configured) {}
                    @Override public void onConfigureFailed(CameraCaptureSession failed) {}
                });
        SessionConfiguration copy = roundTrip(session, SessionConfiguration.CREATOR);
        check(copy.equals(session) && copy.getOutputConfigurations().get(0).getConfiguredSize().equals(size)
                && copy.getOutputConfigurations().get(0).getMirrorMode() == OutputConfiguration.MIRROR_MODE_H,
                "Camera session parcels deferred output size and mirror mode");

        CameraMetadataNative resultMetadata = new CameraMetadataNative();
        resultMetadata.set(CaptureResult.SENSOR_TIMESTAMP, 123L);
        TotalCaptureResult result = new TotalCaptureResult("logical", resultMetadata, request, 7, 41,
                Collections.emptyList(), 3, Collections.emptyMap());
        CaptureFailure failure = new CaptureFailure(request, CaptureFailure.REASON_ERROR, false, 7, 41, null);
        check(result.getRequest() == request && result.getFrameNumber() == 41
                && result.get(CaptureResult.SENSOR_TIMESTAMP) == 123L
                && failure.getSequenceId() == 7 && !failure.wasImageCaptured(),
                "Capture results and failures retain sequence, frame and request identity");
    }

    private static void verifyTelephonyContracts(Activity activity) {
        TelephonyManager telephony = activity.getSystemService(TelephonyManager.class);
        SubscriptionManager subscriptions = activity.getSystemService(SubscriptionManager.class);
        check(telephony == activity.getSystemService(Context.TELEPHONY_SERVICE)
                && subscriptions == activity.getSystemService(Context.TELEPHONY_SUBSCRIPTION_SERVICE)
                && subscriptions.getActiveSubscriptionInfoList().isEmpty()
                && telephony.getAllCellInfo().isEmpty(),
                "Telephony and subscription services agree on the absent modem and SIM");

        ServiceState service = roundTrip(telephony.getServiceState(), ServiceState.CREATOR);
        SignalStrength signal = roundTrip(telephony.getSignalStrength(), SignalStrength.CREATOR);
        CellInfoLte cell = new CellInfoLte();
        cell.setCellIdentity(new CellIdentityLte(310, 260, 21, 7, 12));
        CellInfoLte decoded = (CellInfoLte) roundTrip((CellInfo) cell, CellInfo.CREATOR);
        SubscriptionInfo subscription = roundTrip(new SubscriptionInfo.Builder().setId(17)
                .setDisplayName("Travel").build(), SubscriptionInfo.CREATOR);
        check(service.getState() == ServiceState.STATE_POWER_OFF && signal.getLevel() == 0
                && decoded.getCellIdentity().getCi() == 21 && decoded.getCellIdentity().getTac() == 12
                && subscription.getSubscriptionId() == 17 && "Travel".contentEquals(subscription.getDisplayName()),
                "Telephony parcels preserve radio state, cell identity and subscription fields");

        class Listener extends TelephonyCallback implements TelephonyCallback.ServiceStateListener,
                TelephonyCallback.SignalStrengthsListener {
            int calls;
            @Override public void onServiceStateChanged(ServiceState state) {
                if (state.getState() == ServiceState.STATE_POWER_OFF) calls++;
            }
            @Override public void onSignalStrengthsChanged(SignalStrength strength) {
                if (strength.getLevel() == 0) calls++;
            }
        }
        Listener listener = new Listener();
        ArrayList<Runnable> jobs = new ArrayList<>();
        telephony.registerTelephonyCallback(jobs::add, listener);
        telephony.unregisterTelephonyCallback(listener);
        jobs.remove(0).run();
        check(listener.calls == 0, "Unregister cancels a pending telephony callback");
        telephony.registerTelephonyCallback(jobs::add, listener);
        jobs.remove(0).run();
        int[] legacyState = {-1};
        PhoneStateListener legacy = new PhoneStateListener(Runnable::run) {
            @Override public void onServiceStateChanged(ServiceState state) {
                legacyState[0] = state.getState();
            }
        };
        telephony.listen(legacy, PhoneStateListener.LISTEN_SERVICE_STATE);
        telephony.listen(legacy, PhoneStateListener.LISTEN_NONE);
        check(listener.calls == 2 && legacyState[0] == ServiceState.STATE_POWER_OFF,
                "Telephony dispatches current radio state through both listener APIs");
        check("+16505550100".equals(PhoneNumberUtils.normalizeNumber("+1 (650) 555-0100"))
                && "+16505550100".equals(PhoneNumberUtils.formatNumberToE164("650-555-0100", "US"))
                && "+16505550100".equals(PhoneNumberUtils.calledPartyBCDToString(
                    PhoneNumberUtils.numberToCalledPartyBCD("+16505550100"), 0, 7)),
                "PhoneNumberUtils normalizes and encodes dialable numbers");
    }

    private static void verifyBluetoothContracts(Activity activity) {
        BluetoothManager bluetooth = activity.getSystemService(BluetoothManager.class);
        check(bluetooth == activity.getSystemService(Context.BLUETOOTH_SERVICE)
                && bluetooth.getAdapter() == null && BluetoothAdapter.getDefaultAdapter() == null
                && bluetooth.getConnectedDevices(BluetoothProfile.GATT).isEmpty(),
                "Bluetooth reports no adapter or GATT connections");
        BluetoothDevice device = roundTrip(new BluetoothDevice(null, "02:03:04:05:06:07",
                BluetoothDevice.ADDRESS_TYPE_PUBLIC), BluetoothDevice.CREATOR);
        UUID heartRate = UUID.fromString("0000180d-0000-1000-8000-00805f9b34fb");
        UUID measurement = UUID.fromString("00002a37-0000-1000-8000-00805f9b34fb");
        BluetoothGattService service = new BluetoothGattService(heartRate,
                BluetoothGattService.SERVICE_TYPE_PRIMARY);
        BluetoothGattCharacteristic characteristic = new BluetoothGattCharacteristic(measurement,
                BluetoothGattCharacteristic.PROPERTY_NOTIFY, BluetoothGattCharacteristic.PERMISSION_READ);
        BluetoothGattDescriptor descriptor = new BluetoothGattDescriptor(
                UUID.fromString("00002902-0000-1000-8000-00805f9b34fb"),
                BluetoothGattDescriptor.PERMISSION_WRITE);
        characteristic.addDescriptor(descriptor);
        service.addCharacteristic(characteristic);
        BluetoothGattService copiedService = roundTrip(service, BluetoothGattService.CREATOR);
        check(device.getAddress().equals("02:03:04:05:06:07")
                && BluetoothAdapter.checkBluetoothAddress(device.getAddress())
                && !BluetoothAdapter.checkBluetoothAddress("02:03:04:05:06")
                && copiedService.getCharacteristic(measurement).getDescriptor(descriptor.getUuid()) != null,
                "Bluetooth device and GATT service parcels preserve their address and UUIDs");

        ScanRecord record = ScanRecord.parseFromBytes(new byte[] {
                2, 1, 6, 3, 3, 0x0d, 0x18, 4, 9, 'H', 'R', 'M', 0});
        ScanResult result = roundTrip(new ScanResult(device, record, -42, 9000L), ScanResult.CREATOR);
        ScanFilter filter = roundTrip(new ScanFilter.Builder().setDeviceName("HRM")
                .setServiceUuid(new ParcelUuid(heartRate)).build(), ScanFilter.CREATOR);
        ScanSettings settings = roundTrip(new ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                .setReportDelay(200).build(), ScanSettings.CREATOR);
        check(filter.matches(result) && result.getRssi() == -42
                && result.getScanRecord().getAdvertiseFlags() == 6
                && !new ScanFilter.Builder().setDeviceName("other").build().matches(result)
                && settings.getReportDelayMillis() == 200
                && settings.getScanMode() == ScanSettings.SCAN_MODE_LOW_LATENCY,
                "BLE parses advertisements and matches a parceled scan filter and settings");
    }

    private static void verifyUsbContracts(Activity activity) {
        UsbManager usb = activity.getSystemService(UsbManager.class);
        check(usb == activity.getSystemService(Context.USB_SERVICE)
                && usb.getDeviceList().isEmpty() && usb.getAccessoryList() == null,
                "USB service enumerates the guest's detached host bus");
        UsbEndpoint endpoint = new UsbEndpoint(0x82, UsbConstants.USB_ENDPOINT_XFER_BULK, 512, 4);
        UsbInterface intf = new UsbInterface(3, 1, "bulk", UsbConstants.USB_CLASS_VENDOR_SPEC, 0, 0);
        intf.setEndpoints(new UsbEndpoint[] {endpoint});
        UsbConfiguration config = new UsbConfiguration(1, "config", 0x80, 50);
        config.setInterfaces(new UsbInterface[] {intf});
        UsbConfiguration copied = roundTrip(config, UsbConfiguration.CREATOR);
        UsbEndpoint parsed = copied.getInterface(0).getEndpoint(0);
        check(copied.getMaxPower() == 100 && copied.getInterface(0).getAlternateSetting() == 1
                && parsed.getEndpointNumber() == 2 && parsed.getDirection() == UsbConstants.USB_DIR_IN
                && parsed.getMaxPacketSize() == 512 && parsed.getType() == UsbConstants.USB_ENDPOINT_XFER_BULK,
                "USB configuration parcels preserve interface and endpoint descriptors");
        UsbAccessory accessory = new UsbAccessory("Maker", "Reader", null, "1", null, "serial");
        check(!usb.hasPermission(accessory) && usb.openAccessory(accessory) == null,
                "USB rejects access to an accessory that is not attached");
        UsbDevice device = new UsbDevice.Builder("/dev/bus/usb/002/004", 0x18d1, 0x4ee7,
                0, 0, 0, "Maker", "Reader", "1", new UsbConfiguration[] {config},
                "serial", false, false, false, false, false).build(new IUsbSerialReader.Stub() {
                    @Override public String getSerial(String packageName) { return "serial"; }
                });
        UsbDeviceConnection connection = new UsbDeviceConnection(device);
        check(device.getDeviceId() == 2004 && device.getInterfaceCount() == 1
                && !usb.hasPermission(device) && usb.openDevice(device) == null
                && connection.getFileDescriptor() == -1
                && connection.bulkTransfer(endpoint, new byte[4], 4, 100) == -1,
                "USB descriptor identity survives enumeration and detached transfers fail");
        connection.close();
        UsbRequest request = new UsbRequest();
        request.setClientData("bulk");
        check("bulk".equals(request.getClientData()) && request.getEndpoint() == null && !request.cancel(),
                "USB requests retain client data before initialization");
        try {
            request.queue(ByteBuffer.allocate(4));
            throw new IllegalStateException("Uninitialized USB request accepted");
        } catch (IllegalStateException expected) {
            check("request is not initialized".equals(expected.getMessage()), "USB request queue state");
        }
        request.close();
    }

    private static void verifyStandaloneContracts(Activity activity) throws Exception {
        Address address = new Address(Locale.forLanguageTag("en-CA"));
        address.setAddressLine(0, "30 Bay Street");
        address.setLatitude(43.64);
        address.setCountryCode("CA");
        Address decodedAddress = roundTrip(address, Address.CREATOR);
        check("30 Bay Street".equals(decodedAddress.getAddressLine(0)) && decodedAddress.hasLatitude()
                && decodedAddress.getLatitude() == 43.64 && "CA".equals(decodedAddress.getCountryCode()),
                "Address round-trips postal lines and optional coordinates");

        Intent first = new Intent("org.wasmandroid.uismoke.ROOT");
        ArrayList<String> launched = new ArrayList<>();
        Context recordingContext = new ContextWrapper(activity) {
            @Override public void startActivity(Intent intent, Bundle options) {
                launched.add(intent.getAction());
            }
        };
        TaskStackBuilder stack = TaskStackBuilder.create(recordingContext)
                .addNextIntent(first).addNextIntent(new Intent("org.wasmandroid.uismoke.LEAF"));
        stack.startActivities();
        Intent[] intents = stack.getIntents();
        check(stack.getIntentCount() == 2 && intents[0] != first && first.getFlags() == 0
                && (intents[0].getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                && launched.equals(List.of(first.getAction(), intents[1].getAction())),
                "TaskStackBuilder launches its independent intents in parent-first order");
        PendingIntent actionIntent = PendingIntent.getActivity(activity, 73,
                new Intent(activity, SmokeActivity.class), PendingIntent.FLAG_IMMUTABLE);
        RemoteAction action = new RemoteAction(Icon.createWithResource(activity, R.drawable.ic_star_vector),
                "Open", "Open preview", actionIntent);
        action.setEnabled(false);
        action.setShouldShowIcon(false);
        RemoteAction decodedAction = roundTrip(action, RemoteAction.CREATOR);
        PictureInPictureUiState state = new PictureInPictureUiState.Builder().setStashed(true)
                .setTransitioningToPip(true).build();
        PictureInPictureUiState decodedState = roundTrip(state, PictureInPictureUiState.CREATOR);
        check("Open".contentEquals(decodedAction.getTitle()) && !decodedAction.isEnabled()
                && !decodedAction.shouldShowIcon() && decodedState.isStashed()
                && decodedState.isTransitioningToPip(), "RemoteAction and PiP state retain their UI flags");

        android.net.wifi.ScanResult wifi = new android.net.wifi.ScanResult();
        wifi.SSID = "lab";
        wifi.BSSID = "02:03:04:05:06:07";
        wifi.capabilities = "[RSN-PSK+SAE-CCMP][ESS]";
        wifi.frequency = 5180;
        wifi.level = -56;
        android.net.wifi.ScanResult decodedWifi = roundTrip(wifi, android.net.wifi.ScanResult.CREATOR);
        check(decodedWifi.is5GHz() && decodedWifi.level == -56 && "lab".equals(decodedWifi.SSID)
                && Arrays.equals(decodedWifi.getSecurityTypes(),
                    new int[] {WifiInfo.SECURITY_TYPE_PSK, WifiInfo.SECURITY_TYPE_SAE}),
                "Wi-Fi scan results round-trip signal data and decode security capabilities");

        check(NfcAdapter.getDefaultAdapter(activity) == null, "NFC controller discovery reports no adapter");
        NdefMessage message = new NdefMessage(NdefRecord.createUri("https://example.org/tag"));
        NdefMessage decodedMessage = new NdefMessage(message.toByteArray());
        check(message.equals(decodedMessage) && "https://example.org/tag".equals(
                decodedMessage.getRecords()[0].toUri().toString()), "NDEF encodes and parses a URI record");
        Bundle extras = new Bundle();
        extras.putParcelable(Ndef.EXTRA_NDEF_MSG, message);
        extras.putInt(Ndef.EXTRA_NDEF_MAXLENGTH, 512);
        extras.putInt(Ndef.EXTRA_NDEF_CARDSTATE, Ndef.NDEF_MODE_READ_ONLY);
        Tag tag = roundTrip(Tag.createMockTag(new byte[] {1, 2, 3}, new int[] {TagTechnology.NDEF},
                new Bundle[] {extras}, 0), Tag.CREATOR);
        Ndef ndef = Ndef.get(tag);
        check(ndef != null && ndef.getMaxSize() == 512 && !ndef.isWritable()
                && message.equals(ndef.getCachedNdefMessage()) && !ndef.isConnected(),
                "NFC tag parcels preserve cached NDEF data and connection state");
    }

    static void verifyFramework(Activity activity) throws Exception {
        verifySdkContracts(activity);
        verifyEmbeddedPlatformContracts(activity);
        verifyDatabaseAndServiceContracts(activity);
        verifyDynamicArchives(activity);
        verifyAdditionalSdkValues(activity);
        verifyRegionAndSdkContracts(activity);
        verifyLocalProvider();
        verifyImages(activity);
        verifyLocalMedia();
        ColorMatrix color = new ColorMatrix();
        color.setScale(0.5f, 0.75f, 1f, 1f);
        check(color.getArray()[0] == 0.5f && color.getArray()[6] == 0.75f, "ColorMatrix applies channel scales");
        AutoTransition transition = new AutoTransition();
        check(transition.getTransitionCount() == 3, "AutoTransition creates its upstream child transitions");
        check("image/png".equals(MimeTypeMap.getSingleton().getMimeTypeFromExtension("png")), "MIME type lookup");

        Rect bounds = new Rect(1, 2, 21, 42);
        ActivityOptions options = ActivityOptions.makeBasic().setLaunchBounds(bounds);
        check(bounds.equals(new ActivityOptions(options.toBundle()).getLaunchBounds()),
                "ActivityOptions round-trips launch bounds");
        check(VibrationEffect.createOneShot(40, VibrationEffect.DEFAULT_AMPLITUDE).getDuration() == 40,
                "VibrationEffect preserves a one-shot duration");

        var themed = new ContextThemeWrapper(activity, android.R.style.Theme_Material_Light);
        LayoutInflater inflater = LayoutInflater.from(themed);
        for (String name : new String[] {
                "android.widget.AdapterViewFlipper", "android.widget.Chronometer", "android.widget.NumberPicker",
                "android.widget.SearchView", "android.widget.RatingBar",
                "android.widget.TextClock", "android.widget.VideoView", "android.opengl.GLSurfaceView"}) {
            View widget = inflater.createView(name, null, null);
            check(widget.getClass().getName().equals(name), "Inflate " + name);
        }
        PreferenceManager manager = new PreferenceManager(activity, 100);
        PreferenceScreen screen = manager.createPreferenceScreen(themed);
        CheckBoxPreference preference = new CheckBoxPreference(themed);
        preference.setKey("toggle");
        check(screen.addPreference(preference) && screen.findPreference("toggle") == preference,
                "PreferenceScreen finds a real child preference");
        for (String name : new String[] {
                "android.view.PixelCopy$OnPixelCopyFinishedListener", "android.widget.CalendarView",
                "java.nio.MappedByteBuffer", "javax.xml.transform.Transformer",
                "javax.microedition.khronos.opengles.GL10"}) {
            check(Class.forName(name, false, activity.getClassLoader()).getName().equals(name), "Link " + name);
        }
    }

    private static void verifyIcuBridges() throws Exception {
        ULocale french = new ULocale("fr_FR");
        check(french.toLocale().equals(Locale.FRANCE) && "fr-FR".equals(french.toLanguageTag())
                && "Hant".equals(ULocale.addLikelySubtags(new ULocale("zh_TW")).getScript()),
                "ICU locale bridge resolves an identifier and likely script");

        android.icu.util.TimeZone utc = android.icu.util.TimeZone.getTimeZone("UTC");
        android.icu.util.Calendar calendar = android.icu.util.Calendar.getInstance(utc, french);
        calendar.clear();
        calendar.set(2024, android.icu.util.Calendar.FEBRUARY, 29, 13, 5);
        android.icu.text.DateFormat date = new android.icu.text.SimpleDateFormat("d MMMM yyyy HH:mm", french);
        date.setTimeZone(utc);
        String text = date.format(calendar.getTime());
        check("29 février 2024 13:05".equals(text), "ICU date format uses the localized month symbols, got " + text);
        long parsedTime = date.parse(text).getTime();
        check(parsedTime == calendar.getTimeInMillis(), "ICU date format round-trips the time, got " + parsedTime);
        check(android.icu.text.DateFormat.getDateInstance(android.icu.text.DateFormat.SHORT, french)
                instanceof android.icu.text.SimpleDateFormat, "ICU date factory returns a pattern formatter");

        android.icu.text.DecimalFormat decimal = new android.icu.text.DecimalFormat("0.00",
                new android.icu.text.DecimalFormatSymbols(french));
        check("12,50".equals(decimal.format(12.5)) && decimal.parse("12,50").doubleValue() == 12.5
                && android.icu.text.NumberFormat.getIntegerInstance(french).format(42).equals("42"),
                "ICU number format uses the embedded number symbols and parser");

        android.icu.text.BreakIterator graphemes = android.icu.text.BreakIterator.getCharacterInstance(french);
        graphemes.setText("e\u0301x");
        check(graphemes.first() == 0 && graphemes.next() == 2 && !graphemes.isBoundary(1)
                && graphemes.last() == 3 && graphemes.previous() == 2, "ICU BreakIterator keeps grapheme clusters intact");
    }

    private static void verifyEmbeddedPlatformContracts(Activity activity) throws Exception {
        InputManager input = activity.getSystemService(InputManager.class);
        check(input != null && activity.getSystemService(Context.INPUT_SERVICE) == input
                && Arrays.equals(input.getInputDeviceIds(), InputDevice.getDeviceIds()),
                "InputManager shares the guest input device inventory");
        for (int id : input.getInputDeviceIds()) {
            check(input.getInputDevice(id) != null, "InputManager resolves a listed device");
        }

        TextServicesManager textServices = activity.getSystemService(TextServicesManager.class);
        check(textServices != null && !textServices.isSpellCheckerEnabled()
                && textServices.getCurrentSpellCheckerInfo() == null && textServices.getEnabledSpellCheckerInfos().isEmpty(),
                "TextServicesManager reports unavailable spell checking");
        SpellCheckerSession.SpellCheckerSessionParams params = new SpellCheckerSession.SpellCheckerSessionParams.Builder()
                .setLocale(Locale.FRANCE).setSupportedAttributes(1).build();
        check(Locale.FRANCE.equals(params.getLocale()) && params.getSupportedAttributes() == 1,
                "SpellCheckerSession retains the session parameters");

        MediaBrowser browser = new MediaBrowser(activity, new ComponentName(activity, "ProbeMediaService"),
                new MediaBrowser.ConnectionCallback() {}, null);
        browser.connect();
        browser.disconnect();
        check(!browser.isConnected(), "MediaBrowser reports its disconnected state");
        MediaBrowser.MediaItem item = new MediaBrowser.MediaItem(new MediaDescription.Builder().setMediaId("song").build(),
                MediaBrowser.MediaItem.FLAG_PLAYABLE);
        check(item.isPlayable() && !item.isBrowsable() && "song".equals(item.getMediaId()), "MediaBrowser item contract");
        try (MediaDescrambler unused = new MediaDescrambler(1)) {
            throw new AssertionError("The guest must report unavailable conditional access");
        } catch (MediaCasException.UnsupportedCasException expected) {
            // The embedded media service has no conditional access plugin.
        }

        Context audioContext = new ContextWrapper(activity) {
            @Override public int checkCallingOrSelfPermission(String permission) {
                return "android.permission.MODIFY_AUDIO_SETTINGS".equals(permission) ? PackageManager.PERMISSION_GRANTED
                        : super.checkCallingOrSelfPermission(permission);
            }
        };
        AudioManager audio = new AudioManager(audioContext);
        int originalMode = audio.getMode();
        int[] newMode = {-1};
        AudioManager.OnModeChangedListener modeListener = mode -> newMode[0] = mode;
        audio.addOnModeChangedListener(Runnable::run, modeListener);
        int nextMode = originalMode == AudioManager.MODE_RINGTONE ? AudioManager.MODE_NORMAL : AudioManager.MODE_RINGTONE;
        audio.setMode(nextMode);
        check(newMode[0] == nextMode, "AudioManager dispatches mode " + audio.getMode() + ", callback received " + newMode[0]);
        audio.removeOnModeChangedListener(modeListener);
        audio.setMode(originalMode);
        check(newMode[0] == nextMode, "AudioManager stops notifying a removed listener");
        AudioManager.OnCommunicationDeviceChangedListener routeListener = device -> {
            throw new AssertionError("Unexpected communication route");
        };
        audio.addOnCommunicationDeviceChangedListener(Runnable::run, routeListener);
        check(audio.getCommunicationDevice() == null && audio.getAvailableCommunicationDevices().isEmpty(),
                "AudioManager reports available communication routes");
        audio.removeOnCommunicationDeviceChangedListener(routeListener);

        WebViewFactoryProvider provider = WebViewFactory.getProvider();
        check(provider != null && !WebViewFactory.isWebViewSupported() && WebViewFactory.getLoadedPackageInfo() == null
                && provider == WebViewFactory.getProvider()
                && WebSettings.getDefaultUserAgent(activity).equals(provider.getStatics().getDefaultUserAgent(activity)),
                "WebViewFactory exposes embedded statics and reports the platform WebView package state");

        Binder binder = new Binder();
        ServiceManager.addService("uismoke.probe", binder);
        check(ServiceManager.getServiceOrThrow("uismoke.probe") == binder
                && ServiceManager.checkService("uismoke.missing") == null, "ServiceManager resolves local Binder services");

        FingerprintManager fingerprint = activity.getSystemService(FingerprintManager.class);
        check(fingerprint != null && !fingerprint.isHardwareDetected() && !fingerprint.hasEnrolledFingerprints(),
                "FingerprintManager reports absent hardware and enrollment");
        int[] fingerprintError = {0};
        FingerprintManager.AuthenticationCallback authentication = new FingerprintManager.AuthenticationCallback() {
            @Override public void onAuthenticationError(int error, CharSequence message) { fingerprintError[0] = error; }
        };
        Handler immediate = new Handler(activity.getMainLooper()) {
            @Override public boolean sendMessageAtTime(Message message, long time) {
                dispatchMessage(message);
                return true;
            }
        };
        fingerprint.authenticate(null, null, 0, authentication, immediate);
        check(fingerprintError[0] == FingerprintManager.FINGERPRINT_ERROR_HW_NOT_PRESENT,
                "Fingerprint authentication dispatches the unavailable error");
        CancellationSignal canceled = new CancellationSignal();
        canceled.cancel();
        fingerprint.authenticate(null, canceled, 0, authentication, immediate);
        check(fingerprintError[0] == FingerprintManager.FINGERPRINT_ERROR_CANCELED,
                "Fingerprint authentication honors cancellation");

        check(!EGLExt.eglPresentationTimeANDROID(EGL14.EGL_NO_DISPLAY, EGL14.EGL_NO_SURFACE, 1)
                && EGL14.eglGetError() == EGL14.EGL_BAD_DISPLAY, "EGLExt reports an invalid EGL display");
        try (var fence = EGLExt.eglDupNativeFenceFDANDROID(EGL14.EGL_NO_DISPLAY, null)) {
            check(!fence.isValid() && fence.awaitForever(), "EGLExt returns an empty fence for an unsupported sync");
        }
    }

    private static void verifyDateTimeAndText() {
        Instant instant = Instant.parse("2024-02-29T12:34:56.123Z");
        Duration delta = Duration.parse("PT1H2M3.456S");
        check(instant.plus(delta).minus(delta).equals(instant) && delta.toMillis() == 3723456,
                "Instant and Duration preserve fractional seconds");
        check(Clock.fixed(instant, ZoneOffset.UTC).instant().equals(instant)
                && Clock.systemUTC().instant().toEpochMilli() > 0, "Fixed and system clocks provide instants");
        LocalDateTime local = LocalDateTime.parse("2024-02-29T12:34:56");
        check(local.plusDays(1).toLocalDate().equals(LocalDate.of(2024, 3, 1)),
                "LocalDateTime crosses a leap-day boundary");
        ZoneId ny = ZoneId.of("America/New_York");
        ZonedDateTime gap = LocalDateTime.of(2024, 3, 10, 2, 30).atZone(ny);
        check(gap.getHour() == 3 && gap.getOffset().equals(ZoneOffset.ofHours(-4)),
                "Region rules resolve a daylight-saving gap");
        ZonedDateTime overlap = LocalDateTime.of(2024, 11, 3, 1, 30).atZone(ny);
        check(overlap.getOffset().equals(ZoneOffset.ofHours(-4))
                && overlap.withLaterOffsetAtOverlap().getOffset().equals(ZoneOffset.ofHours(-5)),
                "Region rules resolve both sides of a daylight-saving overlap");
        check("2024 Feb 29".equals(DateTimeFormatter.ofPattern("uuuu MMM dd", Locale.US).format(local)),
                "Localized month text participates in pattern formatting");
        check("2/29/24".equals(DateTimeFormatter.ofLocalizedDate(FormatStyle.SHORT)
                .withLocale(Locale.US).format(local.toLocalDate())), "Localized date patterns");
        check(WeekFields.of(Locale.FRANCE).getMinimalDaysInFirstWeek() == 4,
                "WeekFields resolves regional week rules");
        LocalDate iso = LocalDate.of(2024, 2, 29);
        check(HijrahDate.from(iso).toEpochDay() == iso.toEpochDay(), "Hijrah date data is available");

        Bidi bidi = new Bidi("abc שלום", Bidi.DIRECTION_DEFAULT_LEFT_TO_RIGHT);
        check(bidi.baseIsLeftToRight() && bidi.isMixed() && bidi.getRunCount() == 2
                && bidi.getRunStart(1) == 4 && bidi.getRunLevel(1) == 1,
                "Bidi identifies the logical runs of mixed text");
        Object[] visual = {"a", "b", "c"};
        Bidi.reorderVisually(new byte[] {0, 1, 1}, 0, visual, 0, visual.length);
        check("c".equals(visual[1]) && "b".equals(visual[2]), "Bidi visually reorders RTL runs");
        DateFormatSymbols symbols = DateFormatSymbols.getInstance(Locale.FRANCE);
        String[] months = symbols.getMonths();
        check("février".equals(months[1]) && "jeudi".equals(symbols.getWeekdays()[5]),
                "DateFormatSymbols loads French months and weekdays");
        months[1] = "changed";
        check("février".equals(symbols.getMonths()[1]), "DateFormatSymbols defensively copies arrays");
        check(Character.UnicodeBlock.of('A') == Character.UnicodeBlock.BASIC_LATIN
                && Character.UnicodeBlock.forName("Greek and Coptic") == Character.UnicodeBlock.GREEK,
                "Unicode blocks link beside the builtin Character");
    }

    private static void verifySocketChannel() throws Exception {
        SocketChannel channel = SocketChannel.open();
        try {
            check(channel.isOpen() && channel.isBlocking() && !channel.isConnected() && channel.validOps() == 13,
                    "SocketChannel exposes a blocking stream endpoint");
        } finally {
            channel.close();
        }
        try {
            channel.read(ByteBuffer.allocate(1));
            throw new AssertionError("Closed SocketChannel accepted a read");
        } catch (ClosedChannelException expected) {
            check(new FileLockInterruptionException() instanceof IOException
                    && new OverlappingFileLockException() instanceof IllegalStateException,
                    "NIO lock exception hierarchy");
        }
    }

    private static void verifyDynamicArchives(Activity activity) throws Exception {
        var assets = activity.getAssets();
        File directory = activity.getCacheDir();
        File jarPath = new File(directory, "upstream-probe.jar");
        File dexPath = new File(directory, "upstream-probe.dex");
        String name = "org.wasmandroid.dynamic.LoadedPayload";
        try {
            try (InputStream input = assets.open("payload.dex"); FileOutputStream out = new FileOutputStream(dexPath)) {
                byte[] data = new byte[1024];
                int count;
                while ((count = input.read(data)) != -1) out.write(data, 0, count);
            }
            Manifest manifest = new Manifest();
            manifest.getMainAttributes().put(Attributes.Name.MANIFEST_VERSION, "1.0");
            manifest.getMainAttributes().putValue("Probe-Title", "embedded");
            Attributes section = new Attributes();
            section.putValue("Content-Type", "application/dex");
            manifest.getEntries().put("classes.dex", section);
            try (JarOutputStream jar = new JarOutputStream(new FileOutputStream(jarPath), manifest);
                    FileInputStream dex = new FileInputStream(dexPath)) {
                jar.putNextEntry(new JarEntry("classes.dex"));
                byte[] data = new byte[1024];
                int count;
                while ((count = dex.read(data)) != -1) jar.write(data, 0, count);
                jar.closeEntry();
            }
            try (JarFile jar = new JarFile(jarPath)) {
                JarEntry entry = jar.getJarEntry("classes.dex");
                check(entry != null && entry.getSize() > 0
                        && "application/dex".equals(entry.getAttributes().getValue("Content-Type"))
                        && "embedded".equals(jar.getManifest().getMainAttributes().getValue("probe-title")),
                        "JarFile exposes manifest attributes and entry metadata");
                try (InputStream in = jar.getInputStream(entry)) {
                    check(in.read() == 'd' && in.read() == 'e', "JarFile inflates DEX entry contents");
                }
            }
            try (JarInputStream jar = new JarInputStream(new FileInputStream(jarPath))) {
                check(jar.getManifest() != null && "classes.dex".equals(jar.getNextJarEntry().getName())
                        && jar.read() == 'd', "JarInputStream reads the manifest and first payload");
            }

            ClassLoader parent = activity.getClassLoader();
            try {
                parent.loadClass(name);
                throw new AssertionError("Dynamic payload leaked into the fixture class path");
            } catch (ClassNotFoundException expected) {
                // Confirm that the class can only be loaded after opening the archive.
            }
            DelegateLastClassLoader delegate = new DelegateLastClassLoader(jarPath.getPath(), null, parent, false);
            check(delegate.loadClass("java.lang.String") == String.class
                    && delegate.getResource("classes.dex") != null, "DelegateLastClassLoader finds boot and archive entries");
            Class<?> delegated = delegate.loadClass(name);
            check(((Integer) delegated.getMethod("value").invoke(null)) == 37,
                    "DelegateLastClassLoader executes its DEX before consulting the parent");
            DexClassLoader loader = new DexClassLoader(jarPath.getPath(), null, null, parent);
            Class<?> loaded = loader.loadClass(name);
            check(loaded == delegated && ((Integer) loaded.getMethod("value").invoke(null)).intValue() == 37,
                    "DexClassLoader executes code from a DEX-in-JAR");
            DexFile dex = DexFile.loadDex(dexPath.getPath(), null, 0);
            try {
                var entries = dex.entries();
                check(dexPath.getPath().equals(dex.getName()) && entries.hasMoreElements()
                        && name.equals(entries.nextElement()) && !entries.hasMoreElements()
                        && dex.loadClass(name.replace('.', '/'), loader) == loaded
                        && dex.loadClass("java.lang.String", loader) == null,
                        "DexFile enumerates the raw DEX and resolves its own definitions");
            } finally {
                dex.close();
            }
        } finally {
            jarPath.delete();
            dexPath.delete();
        }
    }

    private static void verifyRegionAndSdkContracts(Activity activity) throws Exception {
        verifyFileOptions(activity);

        ParcelUuid uuid = ParcelUuid.fromString("b37d0acf-feec-4c8c-9d0a-09d1edc398c2");
        WorkSource work = new WorkSource(10042);
        check(work.add(10043) && !work.add(10042), "WorkSource merges UIDs without duplicates");
        TimerStat timer = new TimerStat(3, 1234L);
        DhcpInfo dhcp = new DhcpInfo();
        dhcp.ipAddress = 0x0201a8c0;
        Parcel parcel = Parcel.obtain();
        try {
            uuid.writeToParcel(parcel, 0);
            work.writeToParcel(parcel, 0);
            timer.writeToParcel(parcel, 0);
            dhcp.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            check(uuid.equals(ParcelUuid.CREATOR.createFromParcel(parcel)), "ParcelUuid round trips its value");
            check(work.equals(WorkSource.CREATOR.createFromParcel(parcel)), "WorkSource round trips attribution");
            TimerStat restored = TimerStat.CREATOR.createFromParcel(parcel);
            check(restored.getCount() == 3 && restored.getTime() == 1234, "TimerStat round trips count and time");
            DhcpInfo config = DhcpInfo.CREATOR.createFromParcel(parcel);
            check(config.ipAddress == dhcp.ipAddress && config.toString().contains("192.168.1.2"),
                    "DhcpInfo exposes IPv4 addresses in network display order");
        } finally {
            parcel.recycle();
        }

        Uri uri = Uri.parse("content://org.wasmandroid.uismoke/items");
        ContentProviderOperation op = ContentProviderOperation.newInsert(uri).withValue("name", "widget").build();
        ContentProviderResult result = op.apply(new ContentProvider() {
            @Override public boolean onCreate() { return true; }
            @Override public Uri insert(Uri target, ContentValues values) {
                check(target.equals(uri) && "widget".equals(values.getAsString("name")), "Operation delivers its values");
                return Uri.withAppendedPath(target, "9");
            }
            @Override public Cursor query(Uri u, String[] p, String s, String[] a, String o) { return null; }
            @Override public int update(Uri u, ContentValues v, String s, String[] a) { return 0; }
            @Override public int delete(Uri u, String s, String[] a) { return 0; }
            @Override public String getType(Uri u) { return null; }
        }, new ContentProviderResult[0], 0);
        check(op.isInsert() && "9".equals(result.uri.getLastPathSegment())
                && "batch".equals(new OperationApplicationException("batch").getMessage()),
                "ContentProviderOperation builds and applies an insert");

        Intent launch = new Intent(Intent.ACTION_VIEW, uri);
        ShortcutInfo shortcut = new ShortcutInfo.Builder(activity, "details")
                .setShortLabel("Details").setIntent(launch).build();
        check("details".equals(shortcut.getId()) && "Details".contentEquals(shortcut.getShortLabel())
                && uri.equals(shortcut.getIntent().getData()), "ShortcutInfo keeps its label and launch intent");
        SQLiteTransactionListener listener = new SQLiteTransactionListener() {
            @Override public void onBegin() { }
            @Override public void onCommit() { }
            @Override public void onRollback() { }
        };
        listener.onBegin();
        listener.onCommit();

        InputMethodInfo ime = new InputMethodInfo("probe.ime", "probe.ime.Keyboard", "Keyboard", "probe.ime.Settings");
        InputMethodSubtype subtype = new InputMethodSubtype.InputMethodSubtypeBuilder()
                .setSubtypeLocale("en_US").setLanguageTag("en-US").setSubtypeMode("keyboard").build();
        check("probe.ime/.Keyboard".equals(ime.getId()) && "probe.ime.Settings".equals(ime.getSettingsActivity())
                && "keyboard".equals(subtype.getMode()) && "en-US".equals(subtype.getLanguageTag()),
                "Input method descriptors preserve the service and subtype");
        check(new SearchEvent(null).getInputDevice() == null
                && DragAndDropPermissions.obtain(DragEvent.obtain(DragEvent.ACTION_DROP, 0, 0, 0, 0,
                        0, 0, null, null, null, null, true)) == null,
                "Search events and local drag events expose their optional platform data");
        verifyCircularReveal(activity);

        var policy = libcore.net.NetworkSecurityPolicy.getInstance();
        NetworkSecurityPolicy security = NetworkSecurityPolicy.getInstance();
        try {
            security.setCleartextTrafficPermitted(false);
            check(!security.isCleartextTrafficPermitted() && !security.isCleartextTrafficPermitted("example.com"),
                    "NetworkSecurityPolicy reports the current process policy");
        } finally {
            libcore.net.NetworkSecurityPolicy.setInstance(policy);
        }
        KeyGenParameterSpec spec = new KeyGenParameterSpec.Builder("probe", KeyProperties.PURPOSE_SIGN)
                .setDigests(KeyProperties.DIGEST_SHA256).setKeySize(2048).build();
        String[] digests = spec.getDigests();
        digests[0] = "changed";
        check("probe".equals(spec.getKeystoreAlias()) && spec.getKeySize() == 2048
                && spec.getPurposes() == KeyProperties.PURPOSE_SIGN && "SHA-256".equals(spec.getDigests()[0]),
                "KeyGenParameterSpec builds an immutable key configuration");
        check(new NetworkErrorException("network").getMessage().equals("network")
                && SSLCertificateSocketFactory.getDefault(500) instanceof SSLCertificateSocketFactory,
                "Network exception and TLS factory contracts are available");

        ClassValue<String> classValue = new ClassValue<>() {
            private int value;
            @Override protected String computeValue(Class<?> type) { return type.getName() + ++value; }
        };
        check("java.lang.String1".equals(classValue.get(String.class))
                && "java.lang.String1".equals(classValue.get(String.class)), "ClassValue caches a computed value");
        classValue.remove(String.class);
        check("java.lang.String2".equals(classValue.get(String.class)), "ClassValue recomputes after removal");
        Locale locale = new Locale.Builder().setLanguage("sr").setScript("Latn").setRegion("RS")
                .setUnicodeLocaleKeyword("nu", "latn").build();
        check("sr-Latn-RS-u-nu-latn".equals(locale.toLanguageTag())
                && "latn".equals(locale.getUnicodeLocaleType("nu"))
                && locale.equals(new Locale.Builder().setLocale(locale).build()), "Locale.Builder retains extensions");
        ProcessBuilder builder = new ProcessBuilder("getprop", "ro.build.version.sdk");
        check(builder.command().size() == 2 && builder.directory() == null, "ProcessBuilder keeps argument boundaries");
        Process process = builder.start();
        check(process.getInputStream().read() >= 0 && process.waitFor() == 0,
                "ProcessBuilder executes an embedded system command");
        check(new UnknownError("vm").getMessage().equals("vm"), "UnknownError links to its VM error superclass");

        SoundPool pool = new SoundPool.Builder().setMaxStreams(2).build();
        pool.setOnLoadCompleteListener((owner, sample, status) -> { });
        check(pool.load("/missing.wav", 1) == 0 && pool.play(1, 1, 1, 1, 0, 1) == 0,
                "SoundPool reports unavailable playback using its return values");
        pool.release();
        MediaActionSound action = new MediaActionSound();
        action.release();
        check(AudioEffect.queryEffects().length == 0 && !AcousticEchoCanceler.isAvailable()
                && !NoiseSuppressor.isAvailable() && AcousticEchoCanceler.create(1) == null,
                "Audio effect discovery reports an empty DSP catalog");
        MediaRecorder recorder = new MediaRecorder(activity);
        try {
            recorder.setAudioSource(MediaRecorder.AudioSource.MIC);
            recorder.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
            recorder.setOutputFile(new File(activity.getCacheDir(), "unavailable-recorder.mp4"));
            try {
                recorder.prepare();
                throw new AssertionError("Unavailable media recording must throw IOException");
            } catch (IOException expected) {
                check(recorder.getActiveRecordingConfiguration() == null, "MediaRecorder has no active capture");
            }
        } finally {
            recorder.release();
        }

        try (InputStream input = activity.getResources().openRawResource(R.drawable.single_pixel_patch)) {
            BitmapRegionDecoder region = BitmapRegionDecoder.newInstance(input);
            try {
                check(region.getWidth() > 0 && region.getHeight() > 0
                        && region.decodeRegion(new Rect(0, 0, 1, 1), null).getWidth() == 1,
                        "AssetInputStream uses its live image asset handle");
            } finally {
                region.recycle();
            }
        }
        try (InputStream input = activity.getResources().openRawResource(R.drawable.single_pixel_patch)) {
            Movie movie = Movie.decodeStream(input);
            check(movie != null && movie.width() > 0 && movie.duration() == 0, "Movie decodes a still image from an asset");
        }
    }

    private static void verifyFileOptions(Activity activity) throws Exception {
        CopyOption replace = StandardCopyOption.valueOf("REPLACE_EXISTING");
        OpenOption write = StandardOpenOption.WRITE;
        check(replace == StandardCopyOption.REPLACE_EXISTING
                && StandardCopyOption.values()[2] == StandardCopyOption.ATOMIC_MOVE
                && StandardOpenOption.valueOf("WRITE") == write && LinkOption.NOFOLLOW_LINKS instanceof CopyOption
                && LinkOption.NOFOLLOW_LINKS instanceof OpenOption, "NIO options retain their enum values and interfaces");
        File source = new File(activity.getCacheDir(), "copy-source.bin");
        File target = new File(activity.getCacheDir(), "copy-target.bin");
        byte[] bytes = {13, 21, 34};
        try {
            try (FileOutputStream file = new FileOutputStream(source)) {
                file.write(bytes);
            }

            var constructor = ParcelFileDescriptor.class.getDeclaredConstructor(FileDescriptor.class);
            constructor.setAccessible(true);
            try (FileInputStream file = new FileInputStream(source)) {
                var descriptor = constructor.newInstance(file.getFD());
                try (var input = new ParcelFileDescriptor.AutoCloseInputStream(descriptor)) {
                    check(input.read() == 13, "AutoCloseInputStream reads the wrapped descriptor");
                }
                check(!file.getFD().valid(), "AutoCloseInputStream closes the descriptor");
            }
            try (FileOutputStream file = new FileOutputStream(target)) {
                var descriptor = constructor.newInstance(file.getFD());
                try (var output = new ParcelFileDescriptor.AutoCloseOutputStream(descriptor)) {
                    output.write(55);
                }
                check(!file.getFD().valid(), "AutoCloseOutputStream closes the descriptor");
            }
            try (FileInputStream file = new FileInputStream(target)) {
                check(file.read() == 55 && file.read() == -1, "AutoCloseOutputStream writes data");
            }
        } finally {
            source.delete();
            target.delete();
        }
    }

    private static void verifyCircularReveal(Activity activity) {
        FrameLayout frame = new FrameLayout(activity);
        View view = new View(activity);
        view.setBackgroundColor(0xff4477aa);
        frame.addView(view, new FrameLayout.LayoutParams(24, 24));
        int size = View.MeasureSpec.makeMeasureSpec(24, View.MeasureSpec.EXACTLY);
        frame.measure(size, size);
        frame.layout(0, 0, 24, 24);
        ValueAnimator reveal = (ValueAnimator) ViewAnimationUtils.createCircularReveal(view, 12, 12, 2, 10);
        reveal.setDuration(100);
        reveal.setCurrentPlayTime(50);
        Bitmap canvasPixels = Bitmap.createBitmap(24, 24, Bitmap.Config.ARGB_8888);
        frame.draw(new Canvas(canvasPixels));
        check(canvasPixels.getPixel(12, 12) == 0xff4477aa && canvasPixels.getPixel(1, 1) == 0,
                "ViewAnimationUtils drives a software circular reveal");
    }

    private static void verifyAdditionalSdkValues(Activity activity) throws Exception {
        StringWriter json = new StringWriter();
        try (JsonWriter writer = new JsonWriter(json)) {
            writer.beginObject().name("message").value("line\nquoted \"value\"");
            writer.name("skip").beginArray().value(1).nullValue().endArray();
            writer.name("ready").value(true).endObject();
        }
        try (JsonReader reader = new JsonReader(new StringReader(json.toString()))) {
            reader.beginObject();
            check("message".equals(reader.nextName()) && reader.peek() == JsonToken.STRING
                    && "line\nquoted \"value\"".equals(reader.nextString()), "JSON escapes round-trip");
            check("skip".equals(reader.nextName()), "JSON reader reaches the nested array");
            reader.skipValue();
            check("ready".equals(reader.nextName()) && reader.nextBoolean(), "JSON reader resumes after skipping");
            reader.endObject();
            check(reader.peek() == JsonToken.END_DOCUMENT, "JSON reader reaches the end of the document");
        }
        StringBuilder lines = new StringBuilder();
        new StringBuilderPrinter(lines).println("entry");
        check("entry\n".contentEquals(lines), "StringBuilderPrinter appends a line break");

        Date before = new Date(1700000000000L);
        Date after = new Date(1800000000000L);
        SslCertificate certificate = new SslCertificate("CN=example.test,O=Example", "CN=Issuer", before, after);
        SslCertificate restored = SslCertificate.restoreState(SslCertificate.saveState(certificate));
        check(restored != null && "example.test".equals(restored.getIssuedTo().getCName())
                && "Issuer".equals(restored.getIssuedBy().getCName())
                && before.equals(restored.getValidNotBeforeDate()), "SSL certificate state preserves DN and validity");
        InputDevice keyboard = InputDevice.getDevice(-1);
        check(keyboard != null && keyboard.isVirtual() && keyboard.supportsSource(InputDevice.SOURCE_KEYBOARD)
                && InputDevice.getDeviceIds().length > 0, "InputDevice provides the embedded keyboard");

        ConfigurationInfo config = new ConfigurationInfo();
        config.reqGlEsVersion = 0x00030002;
        Parcel parcel = Parcel.obtain();
        try {
            config.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            check("3.2".equals(ConfigurationInfo.CREATOR.createFromParcel(parcel).getGlEsVersion()),
                    "ConfigurationInfo round-trips its GLES version");
        } finally {
            parcel.recycle();
        }
        Intent data = new Intent("org.wasmandroid.RESULT");
        Instrumentation.ActivityResult result = new Instrumentation.ActivityResult(Activity.RESULT_OK, data);
        check(result.getResultCode() == Activity.RESULT_OK && result.getResultData() == data,
                "Instrumentation preserves its activity result");
        boolean[] ready = {false};
        new SharedElementCallback() {}.onSharedElementsArrived(List.of(), List.of(), () -> ready[0] = true);
        check(ready[0], "SharedElementCallback signals readiness");
        check(CookieSyncManager.createInstance(activity) == CookieSyncManager.getInstance(),
                "CookieSyncManager retains its singleton");

        MediaScannerConnection scanner = new MediaScannerConnection(activity, null);
        scanner.connect();
        check(scanner.isConnected(), "Media scanner connects to the embedded resolver");
        scanner.disconnect();
        check(!scanner.isConnected(), "Media scanner disconnects");
        File output = new File(activity.getCacheDir(), "unavailable-muxer.mp4");
        try {
            new MediaMuxer(output.getPath(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
            throw new AssertionError("MediaMuxer opened without an encoder");
        } catch (IOException expected) {
            check(!output.exists(), "Unavailable MediaMuxer did not create an output file");
        }
        Uri notification = RingtoneManager.getDefaultUri(RingtoneManager.TYPE_NOTIFICATION);
        check(RingtoneManager.isDefault(notification)
                && RingtoneManager.getDefaultType(notification) == RingtoneManager.TYPE_NOTIFICATION,
                "RingtoneManager preserves the default notification URI contract");
    }

    private static void verifyDecimalFormats() throws Exception {
        DecimalFormat format = new DecimalFormat("#,##0.0;(#,##0.0)", DecimalFormatSymbols.getInstance(Locale.US));
        check("1,234.5".equals(format.format(1234.5)), "DecimalFormat formats grouped decimals");
        check("(1,234.5)".equals(format.format(-1234.5)), "DecimalFormat applies the negative subpattern");
        FieldPosition field = new FieldPosition(NumberFormat.Field.FRACTION);
        StringBuffer result = new StringBuffer("x");
        format.format(1234.5, result, field);
        check("x1,234.5".equals(result.toString()) && field.getBeginIndex() == 7 && field.getEndIndex() == 8,
                "DecimalFormat reports the fractional field in the destination");
        format.setParseBigDecimal(true);
        ParsePosition parsed = new ParsePosition(1);
        check(new BigDecimal("-1234.5").equals(format.parse("x(1,234.5)!", parsed))
                && parsed.getIndex() == 10, "DecimalFormat parses a subpattern and advances the cursor");
        check("1.234,5".equals(NumberFormat.getNumberInstance(Locale.GERMANY).format(1234.5)),
                "NumberFormat uses the requested locale's separators");
        check("1,234".equals(NumberFormat.getIntegerInstance(Locale.US).format(1234.25))
                && NumberFormat.getIntegerInstance(Locale.US).isParseIntegerOnly(), "Integer number format");
        check("25%".equals(NumberFormat.getPercentInstance(Locale.US).format(0.25)), "Percent number format");
        NumberFormat yen = NumberFormat.getCurrencyInstance(Locale.JAPAN);
        String yenAmount = yen.format(12);
        check("JPY".equals(yen.getCurrency().getCurrencyCode()) && yen.getMaximumFractionDigits() == 0
                && "￥12".equals(yenAmount), "Japanese currency format produced " + yenAmount);
        check("1.25E3".equals(new DecimalFormat("0.00E0", DecimalFormatSymbols.getInstance(Locale.US))
                .format(1250L)), "DecimalFormat supports exponent patterns");
    }

    private static void verifyZip() throws Exception {
        byte[] payload = {1, 3, 3, 7, 9, 11, 17, 4, 0, 127};
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (ZipOutputStream zip = new ZipOutputStream(bytes)) {
            zip.setComment("embedded ZIP");
            zip.putNextEntry(new ZipEntry("one/file.bin"));
            zip.write(payload);
            zip.closeEntry();
            ZipEntry empty = new ZipEntry("empty");
            empty.setMethod(ZipEntry.STORED);
            empty.setSize(0);
            empty.setCrc(0);
            zip.putNextEntry(empty);
        }
        try (ZipInputStream zip = new ZipInputStream(new ByteArrayInputStream(bytes.toByteArray()))) {
            check("one/file.bin".equals(zip.getNextEntry().getName())
                    && Arrays.equals(payload, zip.readAllBytes()), "Read back a deflated ZIP entry");
            check("empty".equals(zip.getNextEntry().getName()) && zip.read() == -1
                    && zip.getNextEntry() == null, "Read back a stored ZIP entry and end of archive");
        }
        byte[] hello = {'W', 'i', 'k', 'i', 'p', 'e', 'd', 'i', 'a'};
        ByteArrayOutputStream checked = new ByteArrayOutputStream();
        try (CheckedOutputStream output = new CheckedOutputStream(checked, new Adler32())) {
            output.write(hello);
            check(output.getChecksum().getValue() == 0x11e60398L, "Adler-32 checks writes");
        }
        try (CheckedInputStream input = new CheckedInputStream(new ByteArrayInputStream(checked.toByteArray()),
                new Adler32())) {
            check(Arrays.equals(hello, input.readAllBytes())
                    && input.getChecksum().getValue() == 0x11e60398L, "Adler-32 checks reads");
        }
        CRC32C crc = new CRC32C();
        crc.update(ByteBuffer.wrap("123456789".getBytes("UTF-8")).asReadOnlyBuffer());
        check(crc.getValue() == 0xe3069283L, "CRC-32C handles a read-only buffer");
    }

    private static void verifySecurity() throws Exception {
        byte[] key = new byte[20];
        Arrays.fill(key, (byte) 0x0b);
        Mac hmac = Mac.getInstance("HmacSHA256");
        hmac.init(new SecretKeySpec(key, "HmacSHA256"));
        byte[] message = "Hi There".getBytes("UTF-8");
        byte[] expected = Base64.getDecoder().decode("sDRMYdjbOFNcqK/OrwvxK4gdwgDJgz2nJuk3bC4yz/c=");
        check(hmac.getMacLength() == 32 && Arrays.equals(hmac.doFinal(message), expected)
                && Arrays.equals(hmac.doFinal(message), expected), "HMAC-SHA256 RFC 4231 and reset");

        byte[] publicDer = Base64.getDecoder().decode(
                "MIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQCgy4PPZkOMIV8/A2ZkyJNfJy2r6pVxLzCoPFZkvUe95F8PdFcNdm03c1rS" +
                "vsws08gscVTsNfqkerq1yrtpEJHU7sLk91pachjcXbeN5DMvBLTNzZzNGjrPCkb3bOUHDXIEnh+Z2s6e1HibdnFUlafs5h5U" +
                "+lKEWpecdWsq4QtzcQIDAQAB");
        byte[] privateDer = Base64.getDecoder().decode(
                "MIICdgIBADANBgkqhkiG9w0BAQEFAASCAmAwggJcAgEAAoGBAKDLg89mQ4whXz8DZmTIk18nLavqlXEvMKg8VmS9R73kXw90" +
                "Vw12bTdzWtK+zCzTyCxxVOw1+qR6urXKu2kQkdTuwuT3WlpyGNxdt43kMy8EtM3NnM0aOs8KRvds5QcNcgSeH5nazp7UeJt2" +
                "cVSVp+zmHlT6UoRal5x1ayrhC3NxAgMBAAECgYApFNYQXyhS3RPgnZXDmhtM7E2W5tBXop7j3MaV5mY19erzn9296svspuRF" +
                "g8nWiiVSdYIk94WaEGEzoSBQr5MSVD1MVwkjI1vgimDhz0FmI8MV8DeEAjkFa6ZJwhG81X2nqdCJ0zfvBIONqf2EYHE4aK8k" +
                "9gKVrgobe6QQ16KjIQJBANXSqJhK8KWhADEKf+b9xFyw7uJI/UDqFiskFmbTdsv0eErp8a1lFsVx4N0WFasbXgc13b+tJ3XR" +
                "iDwX15LTgJMCQQDAgx/OZzNNCJ5Pordjx56uuTvy0873U8kRWZeheWxuGK8R5EN08CnPYm4RqcubU8rGVIDvbkQN/w2nSpKb" +
                "WDJrAkBRRabLbACYE+AMw97ln6MZUC8cV33bRJ50e10AbHQFBcELSGyR6ZCEL8q2fgRyaw6MUw8cIeaTw7aykKVhq359AkEA" +
                "k+7vLRP+xw59YOLAHCvUk52CJLqAy2wWEYAQViRRn1TWi2AmOiEnb9bKkEYzUNwV8UwUfGj2YO8C1fAnMrqWmwJAI1z7HnhM" +
                "WnGkTKO9TwUuM7mq3TLXPGjbMqtlSmNT5MeTzB0OE6SGJ6+0ENuuUFwPnYle+CrDb1Cit+6+iRSMBQ==");
        KeyFactory factory = KeyFactory.getInstance("RSA");
        RSAPublicKey rsa = (RSAPublicKey) factory.generatePublic(new X509EncodedKeySpec(publicDer));
        RSAPrivateCrtKey privateKey = (RSAPrivateCrtKey) factory.generatePrivate(new PKCS8EncodedKeySpec(privateDer));
        check("RSA".equals(rsa.getAlgorithm()) && rsa.getPublicExponent().intValue() == 65537
                && Arrays.equals(publicDer, rsa.getEncoded()) && Arrays.equals(privateDer, privateKey.getEncoded()),
                "RSA KeyFactory imports and exports X.509 and PKCS#8 encodings");
        check(factory.getKeySpec(rsa, RSAPublicKeySpec.class).getModulus().equals(privateKey.getModulus()),
                "RSA KeyFactory exposes key specifications");

        Signature verifier = Signature.getInstance("SHA256withRSA");
        verifier.initVerify(rsa);
        byte[] signature = Base64.getDecoder().decode(
                "kcjsO3n1U1YiSyAWOCbx4KYSVHJY/WwlCAv0kaR7+lyFByRYHpD5D536Tz5Gd5x4eGkKTKa/hMd0FIAJdpuHHxKHsMfH0czu" +
                "CsUacuNveaPIB8JRQGaupz+q98kQPUuWg4eCYG+FqcAPCzPcbt/lXHRM5D72fln+e+PxK7cOweY=");
        verifier.update("embedded signature fixture".getBytes("UTF-8"));
        check(verifier.verify(signature), "SHA256withRSA verifies a known signature");
        verifier.update("modified signature fixture".getBytes("UTF-8"));
        check(!verifier.verify(signature), "SHA256withRSA rejects a changed message");
    }

    private static void verifyNetworking() throws Exception {
        InetSocketAddress address = InetSocketAddress.createUnresolved("cache.example", 8080);
        Proxy proxy = new Proxy(Proxy.Type.HTTP, address);
        check(proxy.address().equals(address) && address.isUnresolved() && address.getPort() == 8080,
                "Java proxy address holds the supplied host and port");
        CookieManager cookies = new CookieManager();
        URI endpoint = URI.create("https://example.test/path/file");
        cookies.put(endpoint, Map.of("Set-Cookie", List.of("session=ready; Path=/path; Secure")));
        check(cookies.get(endpoint, Map.of()).get("Cookie").contains("session=ready")
                && !cookies.get(URI.create("https://example.test/other"), Map.of()).containsKey("Cookie")
                && !cookies.get(URI.create("http://example.test/path/file"), Map.of()).containsKey("Cookie"),
                "CookieManager filters cookies by request path");
        check(FunctionalInterface.class.isAnnotation(), "FunctionalInterface links as an annotation");
    }

    private static void verifySdkContracts(Activity activity) throws Exception {
        RemoteException dead = new DeadObjectException("gone");
        check("gone".equals(dead.getMessage()) && new TransactionTooLargeException() instanceof RemoteException,
                "Binder exceptions retain their message and base type");
        ActivityManager manager = (ActivityManager) activity.getSystemService(Activity.ACTIVITY_SERVICE);
        check(manager.getHistoricalProcessExitReasons(null, 0, 0).isEmpty(),
                "The embedded activity manager has an empty process-exit history");
        try (DropBoxManager.Entry entry = new DropBoxManager.Entry("probe", 123L, "report")) {
            Parcel data = Parcel.obtain();
            try {
                entry.writeToParcel(data, 0);
                data.setDataPosition(0);
                try (DropBoxManager.Entry decoded = DropBoxManager.Entry.CREATOR.createFromParcel(data)) {
                    check("probe".equals(decoded.getTag()) && decoded.getTimeMillis() == 123L
                            && "rep".equals(decoded.getText(3)), "Drop box entry round-trips text and metadata");
                }
            } finally {
                data.recycle();
            }
        }
        RenderProcessGoneDetail gone = new RenderProcessGoneDetail() {
            @Override public boolean didCrash() { return true; }
            @Override public int rendererPriorityAtExit() { return 2; }
        };
        check(gone.didCrash() && gone.rendererPriorityAtExit() == 2, "WebView render exit callback contract");
        StringBuilder decision = new StringBuilder();
        SafeBrowsingResponse response = new SafeBrowsingResponse() {
            @Override public void showInterstitial(boolean report) { decision.append("show"); }
            @Override public void proceed(boolean report) { decision.append("proceed"); }
            @Override public void backToSafety(boolean report) { decision.append("back"); }
        };
        response.backToSafety(false);
        check("back".contentEquals(decision) && "message".equals(new WebMessage("message").getData()),
                "WebView message and safe browsing response contracts");

        Uri tree = DocumentsContract.buildTreeDocumentUri("docs.example", "dir/a");
        Uri item = DocumentsContract.buildDocumentUriUsingTree(tree, "child/b");
        check(DocumentsContract.isTreeUri(item) && "dir/a".equals(DocumentsContract.getTreeDocumentId(item))
                && "child/b".equals(DocumentsContract.getDocumentId(item)), "Document URI round-trip");
        check("com.android.contacts".equals(ContactsContract.Contacts.CONTENT_URI.getAuthority())
                && AppOpsManager.OPSTR_CAMERA.equals(AppOpsManager.permissionToOp("android.permission.CAMERA")),
                "Contacts URI authority and app-ops permission mapping");
        StringBuilder notes = new StringBuilder();
        AppOpsManager.OnOpNotedCallback callback = new AppOpsManager.OnOpNotedCallback() {
            @Override public void onNoted(SyncNotedAppOp op) { notes.append(op.getOp()); }
            @Override public void onSelfNoted(SyncNotedAppOp op) { notes.append(op.getAttributionTag()); }
            @Override public void onAsyncNoted(AsyncNotedAppOp op) { notes.append(op.getMessage()); }
        };
        final int cameraOp = 26;
        SyncNotedAppOp noted = new SyncNotedAppOp(AppOpsManager.MODE_ALLOWED, cameraOp, "probe", activity.getPackageName());
        callback.onNoted(noted);
        callback.onSelfNoted(noted);
        callback.onAsyncNoted(new AsyncNotedAppOp(cameraOp, android.os.Process.myUid(), "probe", "message", 1));
        check((AppOpsManager.OPSTR_CAMERA + "probemessage").contentEquals(notes), "Noted app-op callback types");

        ActivityManager activityManager = (ActivityManager) activity.getSystemService(Context.ACTIVITY_SERVICE);
        check(!activityManager.isBackgroundRestricted(), "Embedded app has no background restriction");
        var packages = activity.getPackageManager();
        var launch = packages.getLaunchIntentForPackage("org.wasmandroid.notes");
        check(launch != null && new ComponentName("org.wasmandroid.notes", "org.wasmandroid.notes.MainActivity")
                .equals(launch.getComponent())
                && (launch.getFlags() & Intent.FLAG_ACTIVITY_NEW_TASK) != 0
                && packages.getLaunchIntentForPackage("org.wasmandroid.missing") == null,
                "Launch intent resolves the embedded launcher activity");

        PersistableBundle extras = new PersistableBundle();
        extras.putString("task", "local");
        ComponentName component = new ComponentName(activity, "org.wasmandroid.uismoke.SyncJob");
        JobInfo job = new JobInfo.Builder(17, component).setRequiresCharging(true).setExtras(extras).build();
        Parcel data = Parcel.obtain();
        try {
            job.writeToParcel(data, 0);
            data.setDataPosition(0);
            JobInfo decoded = JobInfo.CREATOR.createFromParcel(data);
            check(decoded.getId() == 17 && component.equals(decoded.getService())
                    && decoded.isRequireCharging() && "local".equals(decoded.getExtras().getString("task")),
                    "JobInfo builder and parcel preserve constraints and extras");
        } finally {
            data.recycle();
        }

        int[] committed = {0};
        try (SurfaceControl.Transaction first = new SurfaceControl.Transaction();
             SurfaceControl.Transaction second = new SurfaceControl.Transaction()) {
            second.addTransactionCommittedListener(Runnable::run, () -> committed[0]++);
            first.merge(second);
            second.apply();
            check(committed[0] == 0, "Surface transaction merge transfers callbacks");
            first.apply();
            first.apply();
            check(committed[0] == 1, "An empty SurfaceControl transaction commits once");
        }
        TextSelection selection = new TextSelection.Builder(1, 4).setEntityType("url", 0.8f).build();
        check(selection.getSelectionStartIndex() == 1 && selection.getSelectionEndIndex() == 4
                && "url".equals(selection.getEntity(0)), "Text selection retains ranked entity metadata");
        Magnifier magnifier = new Magnifier.Builder(activity.getWindow().getDecorView())
                .setSize(96, 48).setInitialZoom(2f).build();
        check(magnifier.getWidth() == 96 && magnifier.getSourceWidth() == 48 && magnifier.getSourceHeight() == 24,
                "Magnifier derives source dimensions from zoom");
        magnifier.dismiss();
    }

    private static void verifyLocalProvider() throws Exception {
        ContentProvider provider = new ContentProvider() {
            @Override public boolean onCreate() { return true; }
            @Override public Cursor query(Uri uri, String[] projection, String selection,
                    String[] selectionArgs, String sortOrder) {
                MatrixCursor cursor = new MatrixCursor(new String[] {"name"});
                cursor.addRow(new Object[] {"local"});
                return cursor;
            }
            @Override public String getType(Uri uri) { return "vnd.test/item"; }
            @Override public Uri insert(Uri uri, ContentValues values) { return null; }
            @Override public int delete(Uri uri, String selection, String[] args) { return 0; }
            @Override public int update(Uri uri, ContentValues values, String selection, String[] args) { return 0; }
            @Override public Bundle call(String method, String arg, Bundle extras) {
                Bundle result = new Bundle();
                result.putString("reply", method + ":" + arg);
                return result;
            }
        };
        Uri uri = Uri.parse("content://probe/items/1");
        ContentProviderClient client = ContentResolver.wrap(provider).acquireContentProviderClient(uri);
        check(client != null && client.getLocalContentProvider() == provider, "Acquire a local content provider client");
        try (ContentProviderClient ignored = client;
             Cursor cursor = client.query(uri, new String[] {"name"}, null, null, null)) {
            check(cursor.moveToFirst() && "local".equals(cursor.getString(0))
                    && "vnd.test/item".equals(client.getType(uri)), "ContentProviderClient calls the provider");
            check("ping:value".equals(client.call("ping", "value", null).getString("reply")), "Local provider RPC");
        }
        try {
            client.getType(uri);
            throw new AssertionError("Closed content provider client accepted a call");
        } catch (IllegalStateException expected) {
            // The previously acquired client no longer permits calls.
        }
    }

    private static void verifyDatabaseAndServiceContracts(Activity activity) throws Exception {
        try (SQLiteDatabase db = SQLiteDatabase.create(null)) {
            db.execSQL("CREATE TABLE items (_id INTEGER, title TEXT)");
            db.execSQL("INSERT INTO items VALUES (1, 'one')");
            db.execSQL("INSERT INTO items VALUES (2, 'two')");
            SQLiteQueryBuilder query = new SQLiteQueryBuilder();
            query.setTables("items");
            query.setProjectionMap(Map.of("_id", "_id", "title", "title"));
            query.setStrict(true);
            query.setStrictColumns(true);
            query.setStrictGrammar(true);
            Cursor first = query.query(db, new String[]{"title"}, "_id = ?", new String[]{"1"}, null, null, null);
            Cursor second = query.query(db, new String[]{"title"}, "_id = ?", new String[]{"2"}, null, null, null);
            check(first instanceof SQLiteCursor && second instanceof SQLiteCursor, "SQLiteQueryBuilder creates upstream cursors");
            try (CrossProcessCursorWrapper cross = new CrossProcessCursorWrapper(
                         new MergeCursor(new Cursor[]{first, second}));
                 CursorWindow window = new CursorWindow("merged")) {
                check(cross.moveToFirst() && "one".equals(cross.getString(0))
                        && cross.moveToNext() && "two".equals(cross.getString(0)),
                        "SQLiteQueryBuilder selects rows and MergeCursor crosses cursor boundaries");
                cross.fillWindow(0, window);
                check(window.getNumRows() == 2 && "two".equals(window.getString(1, 0)),
                        "CrossProcessCursorWrapper fills a window from the merged cursor");
            }
        }

        Uri uri = Uri.parse("content://probe/items/5");
        Parcel parcel = Parcel.obtain();
        try {
            UriPermission permission = new UriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION, 1234);
            permission.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            UriPermission restored = UriPermission.CREATOR.createFromParcel(parcel);
            check(uri.equals(restored.getUri()) && restored.isReadPermission()
                    && !restored.isWritePermission() && restored.getPersistedTime() == 1234,
                    "UriPermission preserves the URI, modes and grant time");
        } finally {
            parcel.recycle();
        }
        AttributionSource caller = activity.getAttributionSource();
        AttributionSource attribution = new AttributionSource.Builder(caller.getUid())
                .setPackageName(caller.getPackageName()).setAttributionTag("probe").setNext(caller).build();
        check(activity.getPackageName().equals(attribution.getPackageName())
                && "probe".equals(attribution.getAttributionTag()) && caller.equals(attribution.getNext()),
                "AttributionSource preserves app identity, tag and delegation");
        PermissionInfo permission = new PermissionInfo();
        permission.protectionLevel = PermissionInfo.PROTECTION_SIGNATURE | PermissionInfo.PROTECTION_FLAG_PRIVILEGED;
        check(permission.getProtection() == PermissionInfo.PROTECTION_SIGNATURE
                && permission.getProtectionFlags() == PermissionInfo.PROTECTION_FLAG_PRIVILEGED,
                "PermissionInfo splits the base protection and flags");
        FeatureInfo feature = new FeatureInfo();
        feature.reqGlEsVersion = 0x00030002;
        check("3.2".equals(feature.getGlEsVersion()), "FeatureInfo exposes the packed OpenGL version");
        ApplicationStartInfo start = new ApplicationStartInfo(12);
        start.addStartupTimestamp(ApplicationStartInfo.START_TIMESTAMP_LAUNCH, 400);
        check(start.getStartupTimestamps().get(ApplicationStartInfo.START_TIMESTAMP_LAUNCH) == 400L,
                "ApplicationStartInfo retains startup timestamps");
        check(new ComponentCaller(null, null).getPackage() == null, "ComponentCaller has no undisclosed package");

        int[] selected = new int[3];
        Context themed = new ContextThemeWrapper(activity, android.R.style.Theme_Material_Light);
        DatePickerDialog dialog = new DatePickerDialog(themed, (view, year, month, day) -> {
            selected[0] = year;
            selected[1] = month;
            selected[2] = day;
        }, 2025, 0, 8);
        dialog.updateDate(2028, 4, 19);
        dialog.onClick(dialog, DialogInterface.BUTTON_POSITIVE);
        check(Arrays.equals(selected, new int[]{2028, 4, 19}), "DatePickerDialog dispatches the selected date");

        GeomagneticField field = new GeomagneticField(37.77f, -122.42f, 10f, 1720000000000L);
        check(field.getFieldStrength() > 45000 && field.getFieldStrength() < 55000
                && field.getDeclination() > 8 && field.getDeclination() < 18,
                "GeomagneticField calculates the local field from the geographic coordinates");
        try (SharedMemory memory = SharedMemory.create("probe", 16)) {
            ByteBuffer writable = memory.mapReadWrite();
            ByteBuffer view = memory.map(OsConstants.PROT_READ, 4, 4);
            writable.putInt(4, 0x12345678);
            check(memory.getSize() == 16 && view.isReadOnly() && view.getInt(0) == 0x12345678,
                    "SharedMemory mappings share storage and enforce read-only access");
            check(memory.setProtect(OsConstants.PROT_READ) && !memory.setProtect(OsConstants.PROT_READ
                    | OsConstants.PROT_WRITE), "SharedMemory protection can only be reduced");
            try {
                memory.mapReadWrite();
                throw new AssertionError("A reduced region must reject a new writable mapping");
            } catch (ErrnoException expected) {
                check(expected.errno == OsConstants.EACCES, "SharedMemory reports the protection error");
            }
            SharedMemory.unmap(view);
            SharedMemory.unmap(writable);
        }

        NsdServiceInfo service = new NsdServiceInfo();
        service.setServiceName("test");
        service.setServiceType("_http._tcp");
        service.setPort(1234);
        service.setAttribute("path", "/probe");
        check(service.getPort() == 1234 && "/probe".equals(new String(service.getAttributes().get("path"))),
                "NsdServiceInfo retains DNS-SD metadata and text attributes");
        NsdManager nsd = activity.getSystemService(NsdManager.class);
        int[] failure = {-1};
        nsd.resolveService(service, Runnable::run, new NsdManager.ResolveListener() {
            @Override public void onResolveFailed(NsdServiceInfo info, int error) { failure[0] = error; }
            @Override public void onServiceResolved(NsdServiceInfo info) { throw new AssertionError("Unexpected discovery"); }
        });
        check(failure[0] == NsdManager.FAILURE_INTERNAL_ERROR, "NSD reports an unavailable discovery service");
        MediaProjectionManager projection = activity.getSystemService(MediaProjectionManager.class);
        check(projection.createScreenCaptureIntent().getComponent() != null
                && projection.getMediaProjection(Activity.RESULT_CANCELED, null) == null,
                "MediaProjectionManager builds a consent request and handles cancellation");
        VibratorManager vibrators = activity.getSystemService(VibratorManager.class);
        check(vibrators.getVibratorIds().length == 0 && !vibrators.getDefaultVibrator().hasVibrator(),
                "VibratorManager exposes hardware absence");
        var mediaUser = new MediaSessionManager.RemoteUserInfo(activity.getPackageName(), 23, 10123);
        check(mediaUser.getPid() == 23 && mediaUser.getUid() == 10123, "MediaSession retains remote client identity");
        check(new AccessibilityServiceInfo().getCapabilities() == 0
                && "sms".equals(Telephony.Sms.CONTENT_URI.getAuthority())
                && !CamcorderProfile.hasProfile(CamcorderProfile.QUALITY_HIGH),
                "Accessibility, SMS provider and camcorder data contracts resolve");

        Bitmap input = Bitmap.createBitmap(16, 8, Bitmap.Config.ARGB_8888);
        input.eraseColor(0xff000000);
        for (int y = 0; y < 8; ++y) {
            for (int x = 8; x < 16; ++x) input.setPixel(x, y, 0xffffffff);
        }
        RenderScript rs = RenderScript.create(activity);
        Allocation original = Allocation.createFromBitmap(rs, input);
        Allocation blurred = Allocation.createTyped(rs, original.getType());
        ScriptIntrinsicBlur blur = ScriptIntrinsicBlur.create(rs, Element.U8_4(rs));
        blur.setInput(original);
        blur.setRadius(3);
        blur.forEach(blurred);
        Bitmap result = Bitmap.createBitmap(16, 8, Bitmap.Config.ARGB_8888);
        blurred.copyTo(result);
        int edge = result.getPixel(7, 4) & 255;
        check(edge > 64 && edge < 128 && result.getPixel(0, 4) == 0xff000000,
                "ScriptIntrinsicBlur blends a bitmap edge in the application context");
        blur.destroy();
        blurred.destroy();
        original.destroy();
        rs.destroy();
    }

    private static void verifyImages(Activity activity) throws Exception {
        byte[] jpegExif = {
                (byte) 0xff, (byte) 0xd8, (byte) 0xff, (byte) 0xe1, 0, 34,
                'E', 'x', 'i', 'f', 0, 0, 'I', 'I', 42, 0, 8, 0, 0, 0,
                1, 0, 0x12, 0x01, 3, 0, 1, 0, 0, 0, 6, 0, 0, 0,
                0, 0, 0, 0, (byte) 0xff, (byte) 0xd9
        };
        ExifInterface exif = new ExifInterface(new ByteArrayInputStream(jpegExif));
        check(exif.getAttributeInt(ExifInterface.TAG_ORIENTATION, -1) == ExifInterface.ORIENTATION_ROTATE_90,
                "ExifInterface parses the JPEG orientation tag");

        Bitmap input = Bitmap.createBitmap(2, 2, Bitmap.Config.ARGB_8888);
        input.eraseColor(0xff36459a);
        ByteArrayOutputStream png = new ByteArrayOutputStream();
        check(input.compress(Bitmap.CompressFormat.PNG, 100, png), "Encode the image decoder test image");
        ImageDecoder.Source source = ImageDecoder.createSource(ByteBuffer.wrap(png.toByteArray()));
        Bitmap decoded = ImageDecoder.decodeBitmap(source, (decoder, info, original) -> {
            check(info.getSize().getWidth() == 2 && info.getSize().getHeight() == 2
                    && "image/png".equals(info.getMimeType()), "ImageDecoder supplies dimensions and MIME type");
            decoder.setTargetSize(4, 4);
            decoder.setCrop(new Rect(1, 1, 3, 3));
        });
        check(decoded.getWidth() == 2 && decoded.getHeight() == 2 && decoded.getPixel(1, 1) == 0xff36459a,
                "ImageDecoder scales and crops the decoded pixels");

        File path = new File(activity.getCacheDir(), "region-image.png");
        try {
            try (FileOutputStream file = new FileOutputStream(path)) {
                png.writeTo(file);
            }
            try (FileInputStream file = new FileInputStream(path)) {
                check(file.read() == 137, "The encoded image file starts with a PNG signature");
                BitmapRegionDecoder decoder = BitmapRegionDecoder.newInstance(file.getFD(), false);
                try {
                    check(file.read() == 'P' && decoder.decodeRegion(new Rect(1, 1, 2, 2), null)
                            .getPixel(0, 0) == 0xff36459a, "Descriptor region decoding preserves the stream position");
                } finally {
                    decoder.recycle();
                }
            }
        } finally {
            path.delete();
        }

        try (ImageReader reader = ImageReader.newInstance(12, 16, ImageFormat.YUV_420_888, 2)) {
            check(reader.getWidth() == 12 && reader.getHeight() == 16 && reader.getMaxImages() == 2
                    && reader.acquireNextImage() == null, "ImageReader tracks dimensions and empty image availability");
        }
    }

    private static void verifyLocalMedia() throws Exception {
        byte[] wav = pcmWave();
        try (MediaMetadataRetriever metadata = new MediaMetadataRetriever()) {
            metadata.setDataSource(mediaSource(wav));
            check("audio/wav".equals(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_MIMETYPE))
                    && "100".equals(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION))
                    && "yes".equals(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_HAS_AUDIO)),
                    "MediaMetadataRetriever reads the WAV format and duration");
        }
        MediaExtractor extractor = new MediaExtractor();
        try {
            extractor.setDataSource(mediaSource(wav));
            check(extractor.getTrackCount() == 1
                    && extractor.getTrackFormat(0).getInteger(MediaFormat.KEY_SAMPLE_RATE) == 8000, "PCM audio track");
            extractor.selectTrack(0);
            ByteBuffer sample = ByteBuffer.allocate(1600);
            check(extractor.readSampleData(sample, 0) == 1600 && sample.getShort(0) == 0x3412
                    && extractor.getSampleTime() == 0 && !extractor.advance(), "MediaExtractor returns the PCM sample");
        } finally {
            extractor.release();
        }

        MediaPlayer player = new MediaPlayer();
        try {
            int[] prepared = {0};
            player.setOnPreparedListener(mp -> prepared[0]++);
            player.setDataSource(mediaSource(wav));
            player.prepare();
            check(prepared[0] == 1 && player.getDuration() == 100
                    && player.getTrackInfo()[0].getTrackType() == MediaPlayer.TrackInfo.MEDIA_TRACK_TYPE_AUDIO,
                    "MediaPlayer prepares a PCM source and exposes track information");
            player.seekTo(50);
            check(player.getCurrentPosition() == 50, "MediaPlayer seeks in a local track");
            player.start();
            check(player.isPlaying(), "MediaPlayer starts the PCM audio output");
            player.pause();
            check(!player.isPlaying(), "MediaPlayer pauses");
        } finally {
            player.release();
        }
        AudioRecord record = new AudioRecord(1, 8000, AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT, 320);
        try {
            check(record.getState() == AudioRecord.STATE_UNINITIALIZED
                    && record.read(new byte[16], 0, 16) == AudioRecord.ERROR_INVALID_OPERATION,
                    "AudioRecord reports unavailable capture through the API state");
        } finally {
            record.release();
        }
    }

    private static MediaDataSource mediaSource(byte[] bytes) {
        return new MediaDataSource() {
            @Override public int readAt(long position, byte[] target, int offset, int length) {
                if (length == 0) return 0;
                if (position >= bytes.length) return -1;
                int count = Math.min(length, bytes.length - (int) position);
                System.arraycopy(bytes, (int) position, target, offset, count);
                return count;
            }
            @Override public long getSize() { return bytes.length; }
            @Override public void close() {}
        };
    }

    private static byte[] pcmWave() {
        ByteBuffer wave = ByteBuffer.allocate(44 + 1600).order(ByteOrder.LITTLE_ENDIAN);
        wave.put(new byte[] {'R', 'I', 'F', 'F'}).putInt(36 + 1600);
        wave.put(new byte[] {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '}).putInt(16);
        wave.putShort((short) 1).putShort((short) 1).putInt(8000).putInt(16000);
        wave.putShort((short) 2).putShort((short) 16);
        wave.put(new byte[] {'d', 'a', 't', 'a'}).putInt(1600).putShort((short) 0x1234);
        return wave.array();
    }
}
