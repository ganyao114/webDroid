package android.bluetooth;

/** The embedded device has no local Bluetooth adapter. */
public final class BluetoothAdapter {
    public static final int STATE_DISCONNECTED = 0;

    private BluetoothAdapter() {}

    public static BluetoothAdapter getDefaultAdapter() {
        return null;
    }

    public boolean isEnabled() {
        return false;
    }

    public int getProfileConnectionState(int profile) {
        return STATE_DISCONNECTED;
    }
}
