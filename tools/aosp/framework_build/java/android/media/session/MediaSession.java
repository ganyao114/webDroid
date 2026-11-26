package android.media.session;

import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.media.MediaMetadata;
import android.media.Rating;
import android.os.Binder;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Parcel;
import android.os.Parcelable;
import android.os.ResultReceiver;
import android.util.ArrayMap;
import android.view.KeyEvent;

import java.util.Objects;
import java.util.function.Consumer;

/** A media session whose token can be used by controllers in the embedded process. */
public final class MediaSession {
    public static final int FLAG_HANDLES_MEDIA_BUTTONS = 1;
    public static final int FLAG_HANDLES_TRANSPORT_CONTROLS = 2;

    private final Context context;
    private final Token token = new Token(new SessionBinder(this));
    private final ArrayMap<MediaController.Callback, Handler> controllers = new ArrayMap<>();
    private Callback callback;
    private Handler callbackHandler;
    private PendingIntent mediaButtonReceiver;
    private boolean active;
    private boolean released;
    int flags;
    PendingIntent sessionActivity;
    MediaMetadata metadata;
    PlaybackState playbackState;

    public MediaSession(Context context, String tag) {
        this.context = Objects.requireNonNull(context);
        if (tag == null || tag.isEmpty()) throw new IllegalArgumentException("empty session tag");
    }

    public Token getSessionToken() { return token; }
    public MediaController getController() { return new MediaController(context, token); }
    public void setFlags(int flags) { this.flags = flags; }
    public void setActive(boolean active) { if (!released) this.active = active; }
    public boolean isActive() { return active; }
    public void setSessionActivity(PendingIntent activity) { sessionActivity = activity; }
    public void setMediaButtonReceiver(PendingIntent receiver) { mediaButtonReceiver = receiver; }

    public void setCallback(Callback callback) { setCallback(callback, null); }

    public void setCallback(Callback callback, Handler handler) {
        if (released) return;
        this.callback = callback;
        callbackHandler = callback == null ? null : handler == null ? new Handler() : handler;
    }

    public void setMetadata(MediaMetadata metadata) {
        if (released) return;
        this.metadata = metadata;
        notifyControllers(controller -> controller.onMetadataChanged(metadata));
    }

    public void setPlaybackState(PlaybackState state) {
        if (released) return;
        playbackState = state;
        notifyControllers(controller -> controller.onPlaybackStateChanged(state));
    }

    public void release() {
        if (released) return;
        released = true;
        active = false;
        callback = null;
        callbackHandler = null;
        mediaButtonReceiver = null;
        notifyControllers(MediaController.Callback::onSessionDestroyed);
        controllers.clear();
    }

    String packageName() { return context.getPackageName(); }

    void registerController(MediaController.Callback callback, Handler handler) {
        if (released) handler.post(callback::onSessionDestroyed);
        else controllers.putIfAbsent(callback, handler);
    }

    void unregisterController(MediaController.Callback callback) { controllers.remove(callback); }

    private void notifyControllers(Consumer<MediaController.Callback> action) {
        for (int i = 0; i < controllers.size(); i++) {
            MediaController.Callback target = controllers.keyAt(i);
            controllers.valueAt(i).post(() -> action.accept(target));
        }
    }

    boolean dispatch(Consumer<Callback> action) {
        Callback target = callback;
        return target != null && callbackHandler.post(() -> {
            if (callback == target) action.accept(target);
        });
    }

    boolean dispatchMediaButton(KeyEvent event) {
        if (!active) return false;
        Intent intent = new Intent(Intent.ACTION_MEDIA_BUTTON).putExtra(Intent.EXTRA_KEY_EVENT, event);
        if (dispatch(target -> target.onMediaButtonEvent(intent))) return true;
        if (mediaButtonReceiver == null) return false;
        try {
            mediaButtonReceiver.send(context, 0, intent);
            return true;
        } catch (PendingIntent.CanceledException ignored) {
            return false;
        }
    }

    public abstract static class Callback {
        public void onCommand(String command, Bundle args, ResultReceiver receiver) {}
        public boolean onMediaButtonEvent(Intent intent) { return false; }
        public void onPlay() {}
        public void onPause() {}
        public void onStop() {}
        public void onSeekTo(long position) {}
        public void onSkipToNext() {}
        public void onSkipToPrevious() {}
        public void onSetRating(Rating rating) {}
        public void onCustomAction(String action, Bundle extras) {}
    }

    private static final class SessionBinder extends Binder {
        final MediaSession session;
        SessionBinder(MediaSession session) { this.session = session; }
    }

    public static final class Token implements Parcelable {
        private final IBinder binder;
        private Token(IBinder binder) { this.binder = Objects.requireNonNull(binder); }

        MediaSession localSession() {
            if (binder instanceof SessionBinder local) return local.session;
            throw new IllegalArgumentException("Session token does not refer to this process");
        }

        @Override public boolean equals(Object other) {
            return other instanceof Token token && binder.equals(token.binder);
        }
        @Override public int hashCode() { return binder.hashCode(); }
        @Override public int describeContents() { return 0; }
        @Override public void writeToParcel(Parcel parcel, int flags) { parcel.writeStrongBinder(binder); }

        public static final Creator<Token> CREATOR = new Creator<Token>() {
            @Override public Token createFromParcel(Parcel parcel) { return new Token(parcel.readStrongBinder()); }
            @Override public Token[] newArray(int size) { return new Token[size]; }
        };
    }
}
