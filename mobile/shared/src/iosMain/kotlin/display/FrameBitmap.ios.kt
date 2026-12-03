@file:OptIn(ExperimentalForeignApi::class)

package dev.gnm.nexterm.display

import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asComposeImageBitmap
import kotlinx.cinterop.ExperimentalForeignApi
import kotlinx.cinterop.addressOf
import kotlinx.cinterop.interpretCPointer
import kotlinx.cinterop.plus
import kotlinx.cinterop.ByteVar
import kotlinx.cinterop.usePinned
import org.jetbrains.skia.Bitmap
import org.jetbrains.skia.ColorAlphaType
import org.jetbrains.skia.ColorType
import org.jetbrains.skia.ImageInfo
import platform.posix.memcpy

internal actual class FrameBitmap actual constructor(actual val width: Int, actual val height: Int) {
    private val bitmap = Bitmap()

    init {
        check(bitmap.allocPixels(ImageInfo(width, height, ColorType.RGBA_8888, ColorAlphaType.OPAQUE))) { "cannot allocate a ${width}x$height frame" }
    }

    actual val image: ImageBitmap = bitmap.asComposeImageBitmap()

    actual fun update(pixels: IntArray) {
        val pixmap = bitmap.peekPixels() ?: return
        if (pixmap.rowBytes < width * 4) return
        val target = interpretCPointer<ByteVar>(pixmap.addr) ?: return
        val rowBytes = pixmap.rowBytes
        pixels.usePinned { pinned ->
            if (rowBytes == width * 4) {
                memcpy(target, pinned.addressOf(0), (width.toLong() * height * 4).toULong())
            } else {
                for (row in 0 until height) {
                    memcpy(target + row.toLong() * rowBytes, pinned.addressOf(row * width), (width * 4).toULong())
                }
            }
        }
        bitmap.notifyPixelsChanged()
    }
}

internal actual fun imageBitmapFromRgba(rgba: ByteArray, width: Int, height: Int): ImageBitmap {
    val info = ImageInfo(width, height, ColorType.RGBA_8888, ColorAlphaType.UNPREMUL)
    val bitmap = Bitmap()
    bitmap.allocPixels(info)
    bitmap.installPixels(info, rgba.copyOf(width * height * 4), width * 4)
    return bitmap.asComposeImageBitmap()
}
