package android.app.admin;

import android.content.ComponentName;
import java.util.List;

/** Device policy queries for the embedded single-user system. */
public class DevicePolicyManager {
    public List<ComponentName> getActiveAdmins() { return null; }

    public boolean isProfileOwnerApp(String packageName) { return false; }
}
