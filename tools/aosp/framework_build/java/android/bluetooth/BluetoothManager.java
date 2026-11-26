package android.bluetooth;

import android.content.Context;

/** Provides access to the device's local Bluetooth adapter. */
public final class BluetoothManager {
    /** @hide */
    public BluetoothManager(Context context) {
        java.util.Objects.requireNonNull(context);
    }

    public BluetoothAdapter getAdapter() {
        return BluetoothAdapter.getDefaultAdapter();
    }
}
