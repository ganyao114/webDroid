package android.app.admin;

import android.content.ComponentName;
import java.util.List;

/** Device policy queries for the embedded single-user system. */
public class DevicePolicyManager {
    private final DevicePolicyResourcesManager resources = new DevicePolicyResourcesManager();

    public List<ComponentName> getActiveAdmins() { return null; }

    public boolean isProfileOwnerApp(String packageName) { return false; }

    public DevicePolicyResourcesManager getResources() { return resources; }

    public ManagedSubscriptionsPolicy getManagedSubscriptionsPolicy() {
        return new ManagedSubscriptionsPolicy(ManagedSubscriptionsPolicy.TYPE_ALL_PERSONAL_SUBSCRIPTIONS);
    }
}
