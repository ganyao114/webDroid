package android.media.session;

import android.app.PendingIntent;
import android.content.Context;
import android.media.MediaMetadata;
import android.os.Bundle;
import android.os.Handler;
import android.os.ResultReceiver;
import android.view.KeyEvent;

import java.util.Objects;

/** Talks to a media session registered in the embedded process. */
public final class MediaController {
    private final MediaSession session;

    public MediaController(Context context, MediaSession.Token token) {
        Objects.requireNonNull(context);
        session = Objects.requireNonNull(token).localSession();
    }

    public MediaSession.Token getSessionToken() { return session.getSessionToken(); }
    public String getPackageName() { return session.packageName(); }
    public MediaMetadata getMetadata() { return session.metadata; }
    public PlaybackState getPlaybackState() { return session.playbackState; }
    public PendingIntent getSessionActivity() { return session.sessionActivity; }
    public long getFlags() { return session.flags; }
    public boolean dispatchMediaButtonEvent(KeyEvent event) { return session.dispatchMediaButton(Objects.requireNonNull(event)); }

    public void sendCommand(String command, Bundle args, ResultReceiver receiver) {
        if (command == null || command.isEmpty()) throw new IllegalArgumentException("empty session command");
        session.dispatch(target -> target.onCommand(command, args, receiver));
    }

    public void registerCallback(Callback callback) { registerCallback(callback, null); }

    public void registerCallback(Callback callback, Handler handler) {
        session.registerController(Objects.requireNonNull(callback), handler == null ? new Handler() : handler);
    }

    public void unregisterCallback(Callback callback) { session.unregisterController(Objects.requireNonNull(callback)); }

    public abstract static class Callback {
        public void onPlaybackStateChanged(PlaybackState state) {}
        public void onMetadataChanged(MediaMetadata metadata) {}
        public void onSessionDestroyed() {}
    }
}
