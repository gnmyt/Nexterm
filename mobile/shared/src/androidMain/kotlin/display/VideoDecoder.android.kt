package dev.gnm.nexterm.display

import android.graphics.Bitmap
import android.media.Image
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import java.nio.ByteBuffer
import java.nio.IntBuffer
import java.util.ArrayDeque

private const val AVC = "video/avc"

private fun align16(value: Int) = (value.coerceAtLeast(16) + 15) and 15.inv()

internal actual fun createVideoDecoder(codec: String, width: Int, height: Int, listener: VideoDecoderListener): VideoDecoder? =
    try {
        MediaCodecDecoder(width, height, listener)
    } catch (_: Exception) {
        null
    }

private class MediaCodecDecoder(width: Int, height: Int, private val listener: VideoDecoderListener) : VideoDecoder {
    private val thread = HandlerThread("nexterm-video").apply { start() }
    private val codec = MediaCodec.createDecoderByType(AVC)
    private val lock = Any()
    private val inputs = ArrayDeque<Int>()
    private val pending = ArrayDeque<Pending>()
    private var closed = false
    @Volatile
    private var inFlight = 0

    private class Pending(val data: ByteArray, val offset: Int, val key: Boolean, val frameId: Int)

    override val queueSize: Int get() = inFlight

    init {
        val format = MediaFormat.createVideoFormat(AVC, width.coerceAtLeast(16), height.coerceAtLeast(16)).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            setInteger(MediaFormat.KEY_PRIORITY, 0)
            setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, align16(width) * align16(height) * 3 / 2)
        }
        codec.setCallback(object : MediaCodec.Callback() {
            override fun onInputBufferAvailable(codec: MediaCodec, index: Int) {
                synchronized(lock) {
                    if (closed) return
                    val next = pending.pollFirst()
                    if (next != null) queue(index, next) else inputs.addLast(index)
                }
            }

            override fun onOutputBufferAvailable(codec: MediaCodec, index: Int, info: MediaCodec.BufferInfo) {
                synchronized(lock) {
                    if (closed) return
                    inFlight = (inFlight - 1).coerceAtLeast(0)
                }
                val image = try {
                    codec.getOutputImage(index)
                } catch (_: IllegalStateException) {
                    null
                }
                if (image == null) {
                    release(index)
                    return
                }
                listener.onFrame((info.presentationTimeUs and 0xFFFFFFFFL).toInt(), CodecFrame(image) { release(index) })
            }

            override fun onError(codec: MediaCodec, error: MediaCodec.CodecException) {
                listener.onError(error.diagnosticInfo ?: error.message ?: "decoder error")
            }

            override fun onOutputFormatChanged(codec: MediaCodec, format: MediaFormat) = Unit
        }, Handler(thread.looper))
        codec.configure(format, null, null, 0)
        codec.start()
    }

    private fun release(index: Int) {
        synchronized(lock) {
            if (closed) return
            try {
                codec.releaseOutputBuffer(index, false)
            } catch (_: IllegalStateException) {
            }
        }
    }

    private fun queue(index: Int, item: Pending) {
        val error = try {
            val buffer = codec.getInputBuffer(index)
            val size = item.data.size - item.offset
            if (buffer == null || size > buffer.capacity()) {
                "video frame larger than the decoder buffer"
            } else {
                buffer.clear()
                buffer.put(item.data, item.offset, size)
                codec.queueInputBuffer(index, 0, size, item.frameId.toLong() and 0xFFFFFFFFL, if (item.key) MediaCodec.BUFFER_FLAG_KEY_FRAME else 0)
                return
            }
        } catch (e: IllegalStateException) {
            e.message ?: "decoder rejected a frame"
        }
        inFlight = (inFlight - 1).coerceAtLeast(0)
        listener.onError(error)
    }

    override fun decode(data: ByteArray, offset: Int, key: Boolean, frameId: Int) {
        synchronized(lock) {
            if (closed) return
            inFlight++
            val item = Pending(data, offset, key, frameId)
            val index = inputs.pollFirst()
            if (index != null) queue(index, item) else pending.addLast(item)
        }
    }

    override fun close() {
        synchronized(lock) {
            if (closed) return
            closed = true
            inputs.clear()
            pending.clear()
        }
        try {
            codec.stop()
        } catch (_: IllegalStateException) {
        }
        codec.release()
        thread.quitSafely()
    }
}

private class CodecFrame(private val image: Image, private val onRelease: () -> Unit) : DecodedFrame {
    private val crop = image.cropRect
    override val width: Int = crop.width()
    override val height: Int = crop.height()

    override fun copyTo(target: IntArray, targetWidth: Int, x: Int, y: Int, width: Int, height: Int) {
        val planes = image.planes
        val yPlane = planes[0]
        val uPlane = planes[1]
        val vPlane = planes[2]
        val yRow = yPlane.rowStride
        val yStep = yPlane.pixelStride
        val uRow = uPlane.rowStride
        val uStep = uPlane.pixelStride
        val vRow = vPlane.rowStride
        val vStep = vPlane.pixelStride
        val luma = yPlane.buffer
        val blue = uPlane.buffer
        val red = vPlane.buffer
        val left = crop.left + x
        val top = crop.top + y
        val rowLuma = ByteArray(width * yStep)
        val chromaWidth = (width + (left and 1) + 1) / 2
        val rowBlue = ByteArray(chromaWidth * uStep)
        val rowRed = ByteArray(chromaWidth * vStep)
        for (row in 0 until height) {
            val sy = top + row
            read(luma, sy * yRow + left * yStep, rowLuma, (width - 1) * yStep + 1)
            val cy = sy / 2
            val cx = left / 2
            read(blue, cy * uRow + cx * uStep, rowBlue, (chromaWidth - 1) * uStep + 1)
            read(red, cy * vRow + cx * vStep, rowRed, (chromaWidth - 1) * vStep + 1)
            var out = (y + row) * targetWidth + x
            for (column in 0 until width) {
                val chroma = ((left + column) / 2 - cx)
                target[out++] = yuvToRgba(
                    rowLuma[column * yStep].toInt() and 0xFF,
                    rowBlue[chroma * uStep].toInt() and 0xFF,
                    rowRed[chroma * vStep].toInt() and 0xFF,
                )
            }
        }
    }

    private fun read(buffer: ByteBuffer, at: Int, into: ByteArray, length: Int) {
        val count = minOf(length, buffer.limit() - at, into.size)
        if (count <= 0) return
        buffer.position(at)
        buffer.get(into, 0, count)
    }

    override fun release() {
        image.close()
        onRelease()
    }
}

internal actual class FrameBitmap actual constructor(actual val width: Int, actual val height: Int) {
    private val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
    actual val image: ImageBitmap = bitmap.asImageBitmap()

    actual fun update(pixels: IntArray) {
        bitmap.copyPixelsFromBuffer(IntBuffer.wrap(pixels, 0, width * height))
    }
}

internal actual fun imageBitmapFromRgba(rgba: ByteArray, width: Int, height: Int): ImageBitmap {
    val colors = IntArray(width * height) { i ->
        val o = i * 4
        ((rgba[o + 3].toInt() and 0xFF) shl 24) or ((rgba[o].toInt() and 0xFF) shl 16) or ((rgba[o + 1].toInt() and 0xFF) shl 8) or (rgba[o + 2].toInt() and 0xFF)
    }
    return Bitmap.createBitmap(colors, width, height, Bitmap.Config.ARGB_8888).asImageBitmap()
}
