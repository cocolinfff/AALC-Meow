package io.github.aalc.android.ipc;

import android.os.ParcelFileDescriptor;
import io.github.aalc.android.ipc.IAalcEventCallback;

interface IAalcDaemonService {
    boolean initVirtualDisplay(int width, int height, int dpi);
    int getVirtualDisplayId();
    boolean launchGameOnDisplay(String packageName);
    byte[] captureSingleFramePng();
    boolean injectTestTap(int x, int y, int durationMs);
    boolean injectTestSwipe(int x1, int y1, int x2, int y2, int durationMs);

    /**
     * Starts one executable task pipeline (or a `batch:id1,id2,...` queue).
     *
     * `taskId` is one of `daily_enkephalin`, `daily_enkephalin_dry`, `daily_exp`,
     * `daily_thread`, `daily_rewards`, `mirror_dungeon`, `observe`, `auto` or
     * `batch:<id1>,<id2>,...`; `configJson` is the app's `AalcConfig` encoding
     * (`{}` is valid and keeps every native default).
     *
     * Returns false when the id is unknown or the native core could not start.
     */
    boolean startTaskWithConfig(String resourceDir, String taskId, String configJson);

    /**
     * Injects one key event (P / Enter / Esc) into the virtual display.
     * Key codes are android.view.KeyEvent.KEYCODE_* values.
     */
    boolean injectKeyEvent(int keyCode);

    /** Real OpenCV AALC anchor scan of the current frame; JSON result. */
    String scanAalcAnchorsJson(String resourceDir);

    /** Real RapidOCR PP-OCRv4 over an ROI (w<=0 || h<=0 = full frame); JSON result. */
    String runLiveOcrJson(String resourceDir, int x, int y, int w, int h);

    /** One `best.onnx` inference pass (AALC Mirror Dungeon node detector); JSON result. */
    String benchmarkNodeDetectorJson(String resourceDir);

    /**
     * Installs a verified hot-update zip (lite or full) passed over Binder via a read-only
     * ParcelFileDescriptor into `resourceDir`, invalidating cached native vision handles.
     */
    boolean installAssetBundleFromFd(
        in ParcelFileDescriptor zipFd,
        String resourceDir,
        String sha256,
        boolean isLite
    );

    boolean startCoreLoop(String resourceDir, String mode);
    void stopCoreLoop();
    void registerCallback(IAalcEventCallback callback);
    void unregisterCallback(IAalcEventCallback callback);
    void destroy();
}
