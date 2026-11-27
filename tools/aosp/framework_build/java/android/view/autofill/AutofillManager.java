package android.view.autofill;

import android.graphics.Rect;
import android.view.View;

/** Client for a hosted Android session with no system autofill provider. */
public final class AutofillManager {
    public boolean isEnabled() { return false; }
    public boolean isAutofillSupported() { return false; }
    public boolean hasEnabledAutofillServices() { return false; }

    public void cancel() {}
    public void commit() {}
    public void notifyValueChanged(View view) {}
    public void notifyValueChanged(View view, int virtualId, AutofillValue value) {}
    public void notifyViewEntered(View view) {}
    public void notifyViewEntered(View view, int virtualId, Rect bounds) {}
    public void notifyViewExited(View view) {}
    public void notifyViewExited(View view, int virtualId) {}
    public void notifyViewVisibilityChanged(View view, boolean visible) {}
    public void notifyViewVisibilityChanged(View view, int virtualId, boolean visible) {}
    public void requestAutofill(View view) {}
    public void requestAutofill(View view, int virtualId, Rect bounds) {}
    public void registerCallback(AutofillCallback callback) {}
    public void unregisterCallback(AutofillCallback callback) {}

    public abstract static class AutofillCallback {
        public static final int EVENT_INPUT_SHOWN = 1;
        public static final int EVENT_INPUT_HIDDEN = 2;
        public static final int EVENT_INPUT_UNAVAILABLE = 3;

        public void onAutofillEvent(View view, int event) {}
        public void onAutofillEvent(View view, int virtualId, int event) {}
    }
}
