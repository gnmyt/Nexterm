package dev.gnm.nexterm.display

import androidx.compose.ui.graphics.ImageBitmap
import dev.gnm.nexterm.terminal.TerminalLock
import dev.gnm.nexterm.terminal.withLock
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

data class DisplaySize(val width: Int, val height: Int)

data class RemoteClipboard(val text: String, val serial: Int)

data class DisplayCursor(val image: ImageBitmap?, val hotspotX: Int, val hotspotY: Int)

class DisplayState internal constructor(internal val viewOnly: Boolean) {
    internal lateinit var client: StreamClient
    val keyboard by lazy { DisplayKeyboard(client) }

    private val lock = TerminalLock()
    private var pixels = IntArray(0)
    private var width = 0
    private var height = 0
    private var dirty = false

    private val _revision = MutableStateFlow(0L)
    internal val revision: StateFlow<Long> = _revision.asStateFlow()

    private val _size = MutableStateFlow(DisplaySize(0, 0))
    val size: StateFlow<DisplaySize> = _size.asStateFlow()

    private val _hasFrame = MutableStateFlow(false)
    val hasFrame: StateFlow<Boolean> = _hasFrame.asStateFlow()

    private val _cursor = MutableStateFlow(DisplayCursor(null, 0, 0))
    val cursor: StateFlow<DisplayCursor> = _cursor.asStateFlow()

    private val _canWrite = MutableStateFlow(false)
    val canWrite: StateFlow<Boolean> = _canWrite.asStateFlow()

    private val _clipboard = MutableStateFlow<RemoteClipboard?>(null)
    val clipboard: StateFlow<RemoteClipboard?> = _clipboard.asStateFlow()

    fun paste(text: String) = client.paste(text)

    internal fun setRemoteClipboard(text: String) {
        _clipboard.value = RemoteClipboard(text, (_clipboard.value?.serial ?: 0) + 1)
    }

    private val _error = MutableStateFlow<String?>(null)
    val error: StateFlow<String?> = _error.asStateFlow()

    fun clearError() {
        _error.value = null
    }

    internal fun setError(message: String?) {
        _error.value = message
    }

    internal fun setCanWrite(value: Boolean) {
        _canWrite.value = value && !viewOnly
    }

    internal fun setHasFrame(value: Boolean) {
        _hasFrame.value = value
    }

    internal fun setCursor(cursor: DisplayCursor) {
        _cursor.value = cursor
    }

    internal val pictureWidth get() = width
    internal val pictureHeight get() = height

    internal fun paintFrame(frame: DecodedFrame, region: Region?, frameWidth: Int, frameHeight: Int) {
        lock.withLock {
            if (region == null) {
                if (frameWidth != width || frameHeight != height) {
                    width = frameWidth
                    height = frameHeight
                    pixels = IntArray(width * height)
                }
                frame.copyTo(pixels, width, 0, 0, minOf(width, frame.width), minOf(height, frame.height))
            } else {
                val w = minOf(region.w, width - region.x, frame.width - region.x)
                val h = minOf(region.h, height - region.y, frame.height - region.y)
                if (w > 0 && h > 0) frame.copyTo(pixels, width, region.x, region.y, w, h)
            }
            dirty = true
        }
        if (region == null) _size.value = DisplaySize(width, height)
        _revision.value++
    }

    internal fun paintPixels(x: Int, y: Int, w: Int, h: Int, source: IntArray, offset: Int) {
        lock.withLock {
            val columns = minOf(w, width - x)
            if (columns <= 0 || x < 0 || y < 0) return
            var row = 0
            while (row < h && y + row < height) {
                val from = offset + row * w
                source.copyInto(pixels, (y + row) * width + x, from, from + columns)
                row++
            }
            dirty = true
        }
        _revision.value++
    }

    internal fun publish(spare: FrameBitmap?): FrameBitmap? = lock.withLock {
        if (width == 0 || height == 0 || !dirty) return@withLock null
        val bitmap = if (spare != null && spare.width == width && spare.height == height) spare else FrameBitmap(width, height)
        bitmap.update(pixels)
        dirty = false
        bitmap
    }

    internal fun reset() {
        lock.withLock { dirty = true }
        _hasFrame.value = false
    }
}

internal class Region(val x: Int, val y: Int, val w: Int, val h: Int)
