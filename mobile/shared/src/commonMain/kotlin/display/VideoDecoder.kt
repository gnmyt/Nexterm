package dev.gnm.nexterm.display

import androidx.compose.ui.graphics.ImageBitmap

internal interface DecodedFrame {
    val width: Int
    val height: Int
    fun copyTo(target: IntArray, targetWidth: Int, x: Int, y: Int, width: Int, height: Int)
    fun release()
}

internal interface VideoDecoder {
    val queueSize: Int
    fun decode(data: ByteArray, offset: Int, key: Boolean, frameId: Int)
    fun close()
}

internal interface VideoDecoderListener {
    fun onFrame(frameId: Int, frame: DecodedFrame)
    fun onError(message: String)
}

internal expect fun createVideoDecoder(codec: String, width: Int, height: Int, listener: VideoDecoderListener): VideoDecoder?

internal expect class FrameBitmap(width: Int, height: Int) {
    val width: Int
    val height: Int
    val image: ImageBitmap
    fun update(pixels: IntArray)
}

internal interface AudioPlayer {
    fun push(time: Long, packet: ByteArray)
    fun close()
}

internal expect fun createAudioPlayer(): AudioPlayer?

internal expect fun imageBitmapFromRgba(rgba: ByteArray, width: Int, height: Int): ImageBitmap

internal fun yuvToRgba(y: Int, u: Int, v: Int): Int {
    val c = 298 * (y - 16)
    val d = u - 128
    val e = v - 128
    val r = clampByte((c + 409 * e + 128) shr 8)
    val g = clampByte((c - 100 * d - 208 * e + 128) shr 8)
    val b = clampByte((c + 516 * d + 128) shr 8)
    return OPAQUE_BLACK or (b shl 16) or (g shl 8) or r
}

private fun clampByte(value: Int): Int = if (value < 0) 0 else if (value > 255) 255 else value
