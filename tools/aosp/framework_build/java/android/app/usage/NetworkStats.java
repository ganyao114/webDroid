package android.app.usage;

/** The data types for network usage history in the embedded process. */
public final class NetworkStats implements AutoCloseable {
    private NetworkStats() {}

    public boolean hasNextBucket() { return false; }
    public boolean getNextBucket(Bucket bucket) { return false; }
    @Override public void close() {}

    /** An empty result holder for a network usage query. */
    public static class Bucket {
        public static final int UID_ALL = -1;
        public static final int UID_REMOVED = -4;
        public static final int UID_TETHERING = -5;
        public static final int TAG_NONE = 0;
        public static final int STATE_ALL = -1;
        public static final int STATE_DEFAULT = 1;
        public static final int STATE_FOREGROUND = 2;
        public static final int METERED_ALL = -1;
        public static final int METERED_NO = 1;
        public static final int METERED_YES = 2;
        public static final int ROAMING_ALL = -1;
        public static final int ROAMING_NO = 1;
        public static final int ROAMING_YES = 2;
        public static final int DEFAULT_NETWORK_ALL = -1;
        public static final int DEFAULT_NETWORK_NO = 1;
        public static final int DEFAULT_NETWORK_YES = 2;

        public int getUid() { return 0; }
        public int getTag() { return TAG_NONE; }
        public int getState() { return 0; }
        public int getMetered() { return 0; }
        public int getRoaming() { return 0; }
        public int getDefaultNetworkStatus() { return 0; }
        public long getStartTimeStamp() { return 0; }
        public long getEndTimeStamp() { return 0; }
        public long getRxBytes() { return 0; }
        public long getTxBytes() { return 0; }
        public long getRxPackets() { return 0; }
        public long getTxPackets() { return 0; }
    }
}
