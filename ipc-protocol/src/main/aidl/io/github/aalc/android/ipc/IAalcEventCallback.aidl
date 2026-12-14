package io.github.aalc.android.ipc;

oneway interface IAalcEventCallback {
    void onStateChanged(String stateName, String detail);
    void onLogEvent(int level, String tag, String message, long timestampMs);
    void onError(int errorCode, String message, boolean recoverable);
}
