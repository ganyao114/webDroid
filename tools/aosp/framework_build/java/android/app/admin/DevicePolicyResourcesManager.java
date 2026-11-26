package android.app.admin;

import java.util.Objects;
import java.util.function.Supplier;

/** Resolves default strings as AOSP does when no device policy service is present. */
public class DevicePolicyResourcesManager {
    public String getString(String stringId, Supplier<String> defaultStringLoader) {
        Objects.requireNonNull(stringId, "stringId can't be null");
        return Objects.requireNonNull(defaultStringLoader, "defaultStringLoader can't be null").get();
    }

    public String getString(String stringId, Supplier<String> defaultStringLoader, Object... formatArgs) {
        return getString(stringId, defaultStringLoader);
    }
}
