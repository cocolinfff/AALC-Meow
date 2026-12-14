package io.github.aalc.android.daemon

import android.graphics.Bitmap
import android.graphics.PixelFormat
import android.hardware.HardwareBuffer
import android.media.Image
import android.media.ImageReader
import android.os.Build
import android.os.SystemClock
import android.util.Log
import android.view.Surface
import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import kotlin.math.roundToInt

/**
 * ImageReader-backed frame source for a virtual display.
 *
 * [surface] is handed to the VirtualDisplay; every frame the display renders
 * lands in a direct RGBA buffer here.
 *
 * Two consumers share one ImageReader:
 *  - [acquireLatestRgba]: zero-copy hand-off to JNI for the C++ core loop.
 *  - [capturePreviewJpeg]: bounded-size JPEG for the in-app debug preview.
 *
 * The preview path is built around two hard device constraints:
 *  - **Binder 1 MB transaction limit**: a raw 1280×720 PNG easily exceeds it,
 *    so the preview is downscaled to ≤640×360 and JPEG-compressed (≈30–60 KB).
 *  - **Capture lock**: only the Image acquire + pixel copy happens under the
 *    lock; bitmap scaling and JPEG encoding run afterwards, so the capture
 *    loop is never stalled by an encoder.
 */
class FrameCapturer(val width: Int, val height: Int) {

    private val reader: ImageReader = createReader(width, height)

    val surface: Surface
        get() = reader.surface

    /** Last encoded preview plus its capture timestamp, used (with a warning) only as fallback. */
    @Volatile
    private var lastPreviewJpeg: ByteArray? = null

    @Volatile
    private var lastPreviewCapturedAtMs: Long = 0L

    @Volatile
    private var lastPreviewSize: String = ""

    /**
     * Acquires the newest frame (dropping older queued frames) and invokes
     * [onFrame] with the direct plane buffer. The [Image] is closed before
     * returning, so the callback must consume/copy the buffer there.
     */
    @Synchronized
    fun acquireLatestRgba(
        onFrame: (buffer: ByteBuffer, width: Int, height: Int, stride: Int, timestampMs: Long) -> Unit,
    ): Boolean {
        val image = try {
            reader.acquireLatestImage()
        } catch (t: Throwable) {
            Log.w(TAG, "acquireLatestImage failed", t)
            null
        } ?: return false

        return try {
            val plane = image.planes.firstOrNull() ?: return false
            val buffer = plane.buffer
            // GetDirectBufferAddress returns the base address, so make sure
            // the plane buffer starts at offset 0 before handing it to JNI.
            if (buffer.position() != 0) buffer.position(0)
            onFrame(buffer, width, height, plane.rowStride, SystemClock.elapsedRealtime())
            true
        } catch (t: Throwable) {
            Log.w(TAG, "frame callback failed", t)
            false
        } finally {
            image.close()
        }
    }

    /**
     * Returns one small JPEG preview frame (≤640×360, quality 75).
     *
     * Pixel acquisition/copy happens under the capture lock; scaling and
     * JPEG encoding happen after it. When the display produced no new frame
     * (static screen) the previously encoded frame is returned *explicitly*
     * as a cached frame with its age logged — never silently.
     */
    fun capturePreviewJpeg(): ByteArray? {
        val packed = grabPackedFrame()
        if (packed == null) {
            val cached = lastPreviewJpeg
            if (cached == null) {
                Log.w(TAG, "preview capture: no frame available yet")
                return null
            }
            val ageMs = SystemClock.elapsedRealtime() - lastPreviewCapturedAtMs
            Log.w(
                TAG,
                "preview capture: display produced no new frame; " +
                    "serving cached ${lastPreviewSize} age=${ageMs}ms",
            )
            return cached
        }

        // Outside the capture lock: scaling + JPEG compression are pure CPU work.
        return try {
            val jpeg = packed.encodeJpeg()
            if (jpeg != null) {
                lastPreviewJpeg = jpeg
                lastPreviewCapturedAtMs = SystemClock.elapsedRealtime()
                lastPreviewSize = "${packed.width}×${packed.height} ${jpeg.size}B"
            }
            jpeg
        } catch (t: Throwable) {
            Log.w(TAG, "preview JPEG encode failed", t)
            null
        }
    }

    @Synchronized
    fun close() {
        lastPreviewJpeg = null
        try {
            reader.close()
        } catch (t: Throwable) {
            Log.w(TAG, "ImageReader close failed", t)
        }
    }

    // ------------------------------------------------------------------
    // Pixel acquisition (lock held) / encoding (lock released)
    // ------------------------------------------------------------------

    /**
     * Copies the newest frame into a tight-packed direct RGBA buffer while the
     * [Image] is valid. Only this step needs the capture lock.
     */
    private fun grabPackedFrame(): PackedFrame? {
        // A display that renders continuously almost always has a new image;
        // retry once briefly when the producer is between frames.
        repeat(FRAME_ACQUIRE_ATTEMPTS) { attempt ->
            val frame = grabPackedFrameOnce()
            if (frame != null) return frame
            if (attempt < FRAME_ACQUIRE_ATTEMPTS - 1) {
                try {
                    Thread.sleep(FRAME_ACQUIRE_RETRY_DELAY_MS)
                } catch (_: InterruptedException) {
                    Thread.currentThread().interrupt()
                    return null
                }
            }
        }
        return null
    }

    @Synchronized
    private fun grabPackedFrameOnce(): PackedFrame? {
        val image: Image = try {
            reader.acquireLatestImage()
        } catch (t: Throwable) {
            Log.w(TAG, "grabPackedFrame: acquireLatestImage failed", t)
            return null
        } ?: return null

        return try {
            val plane = image.planes.firstOrNull() ?: return null
            val source = plane.buffer
            val rowStride = plane.rowStride
            val pixelStride = plane.pixelStride
            val rowBytes = width * 4
            val destination = ByteBuffer.allocateDirect(rowBytes * height)

            if (pixelStride == 4 && rowStride == rowBytes) {
                source.position(0)
                source.limit(minOf(source.capacity(), rowBytes * height))
                destination.put(source)
            } else {
                // Repack rows when the producer adds stride padding, so the
                // bitmap receives a tight RGBA buffer.
                for (row in 0 until height) {
                    val base = row * rowStride
                    if (pixelStride == 4) {
                        val rowEnd = (base + rowBytes).coerceAtMost(source.capacity())
                        if (base >= rowEnd) break
                        source.position(base)
                        source.limit(rowEnd)
                        destination.put(source)
                        source.limit(source.capacity())
                    } else {
                        for (col in 0 until width) {
                            val offset = base + col * pixelStride
                            if (offset + 3 >= source.capacity()) break
                            source.position(offset)
                            destination.put(source.get())
                            destination.put(source.get())
                            destination.put(source.get())
                            destination.put(source.get())
                        }
                    }
                }
            }

            destination.position(0)
            PackedFrame(destination, width, height)
        } catch (t: Throwable) {
            Log.w(TAG, "grabPackedFrame: pixel copy failed", t)
            null
        } finally {
            image.close()
        }
    }

    /** One tightly packed RGBA frame that no longer depends on the ImageReader. */
    private class PackedFrame(
        private val pixels: ByteBuffer,
        val width: Int,
        val height: Int,
    ) {
        /**
         * Downscales to ≤[MAX_PREVIEW_WIDTH]×[MAX_PREVIEW_HEIGHT] and compresses
         * as JPEG [PREVIEW_JPEG_QUALITY], keeping the Binder payload far below
         * the 1 MB transaction limit (typical result: 30–60 KB).
         */
        fun encodeJpeg(): ByteArray? {
            val full = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
            var scaled: Bitmap? = null
            try {
                full.copyPixelsFromBuffer(pixels)

                val scale = minOf(
                    1.0f,
                    MAX_PREVIEW_WIDTH.toFloat() / width,
                    MAX_PREVIEW_HEIGHT.toFloat() / height,
                )
                val targetWidth = (width * scale).roundToInt().coerceAtLeast(2)
                val targetHeight = (height * scale).roundToInt().coerceAtLeast(2)

                val toEncode = if (scale < 1.0f) {
                    Bitmap.createScaledBitmap(full, targetWidth, targetHeight, true)
                        .also { scaled = it }
                } else {
                    full
                }

                return ByteArrayOutputStream().use { out ->
                    toEncode.compress(Bitmap.CompressFormat.JPEG, PREVIEW_JPEG_QUALITY, out)
                    out.toByteArray()
                }
            } finally {
                scaled?.recycle()
                full.recycle()
            }
        }
    }

    companion object {
        private const val TAG = "AalcFrames"
        private const val MAX_IMAGES = 2

        /** Binder-safe preview bound: 640×360 JPEG ≈ 30–60 KB. */
        private const val MAX_PREVIEW_WIDTH = 640
        private const val MAX_PREVIEW_HEIGHT = 360
        private const val PREVIEW_JPEG_QUALITY = 75

        private const val FRAME_ACQUIRE_ATTEMPTS = 3
        private const val FRAME_ACQUIRE_RETRY_DELAY_MS = 16L

        /**
         * Android 15 composes virtual-display content on the GPU; without the
         * CPU-read usage flag the ImageReader plane buffer cannot be locked.
         */
        private fun createReader(width: Int, height: Int): ImageReader {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                val usage = HardwareBuffer.USAGE_CPU_READ_OFTEN or
                    HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE
                try {
                    return ImageReader.newInstance(
                        width,
                        height,
                        PixelFormat.RGBA_8888,
                        MAX_IMAGES,
                        usage,
                    )
                } catch (t: Throwable) {
                    Log.w(TAG, "ImageReader(usage=0x${usage.toString(16)}) failed", t)
                }
            }
            return ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, MAX_IMAGES)
        }
    }
}
