@file:OptIn(ExperimentalForeignApi::class)

package dev.gnm.nexterm.display

import kotlinx.cinterop.*
import platform.CoreFoundation.CFDictionaryCreateMutable
import platform.CoreFoundation.CFDictionarySetValue
import platform.CoreFoundation.CFNumberCreate
import platform.CoreFoundation.CFRelease
import platform.CoreFoundation.kCFNumberSInt32Type
import platform.CoreMedia.CMBlockBufferCreateWithMemoryBlock
import platform.CoreMedia.CMBlockBufferRefVar
import platform.CoreMedia.CMBlockBufferReplaceDataBytes
import platform.CoreMedia.CMFormatDescriptionRefVar
import platform.CoreMedia.CMSampleBufferCreateReady
import platform.CoreMedia.CMSampleBufferRefVar
import platform.CoreMedia.CMVideoFormatDescriptionCreateFromH264ParameterSets
import platform.CoreMedia.CMVideoFormatDescriptionRef
import platform.CoreVideo.CVImageBufferRef
import platform.CoreVideo.CVPixelBufferGetBaseAddress
import platform.CoreVideo.CVPixelBufferGetBytesPerRow
import platform.CoreVideo.CVPixelBufferGetHeight
import platform.CoreVideo.CVPixelBufferGetWidth
import platform.CoreVideo.CVPixelBufferLockBaseAddress
import platform.CoreVideo.CVPixelBufferRelease
import platform.CoreVideo.CVPixelBufferRetain
import platform.CoreVideo.CVPixelBufferUnlockBaseAddress
import platform.CoreVideo.kCVPixelBufferLock_ReadOnly
import platform.CoreVideo.kCVPixelBufferPixelFormatTypeKey
import platform.CoreVideo.kCVPixelFormatType_32BGRA
import platform.VideoToolbox.VTDecompressionOutputCallbackRecord
import platform.VideoToolbox.VTDecompressionSessionCreate
import platform.VideoToolbox.VTDecompressionSessionDecodeFrame
import platform.VideoToolbox.VTDecompressionSessionInvalidate
import platform.VideoToolbox.VTDecompressionSessionRef
import platform.VideoToolbox.VTDecompressionSessionRefVar
import platform.VideoToolbox.VTDecodeInfoFlagsVar
import kotlin.concurrent.AtomicInt

internal actual fun createVideoDecoder(codec: String, width: Int, height: Int, listener: VideoDecoderListener): VideoDecoder? =
    ToolboxDecoder(listener)

private const val NAL_SPS = 7
private const val NAL_PPS = 8

private class ToolboxDecoder(val listener: VideoDecoderListener) : VideoDecoder {
    private val self = StableRef.create(this)
    private var format: CMVideoFormatDescriptionRef? = null
    private var session: VTDecompressionSessionRef? = null
    private var sps: ByteArray? = null
    private var pps: ByteArray? = null
    private var closed = false
    val pending = AtomicInt(0)

    override val queueSize: Int get() = pending.value

    override fun decode(data: ByteArray, offset: Int, key: Boolean, frameId: Int) {
        if (closed) return
        val units = nalUnits(data, offset)
        var nextSps: ByteArray? = null
        var nextPps: ByteArray? = null
        var size = 0
        for ((from, to) in units) {
            when (data[from].toInt() and 0x1F) {
                NAL_SPS -> nextSps = data.copyOfRange(from, to)
                NAL_PPS -> nextPps = data.copyOfRange(from, to)
                else -> size += 4 + to - from
            }
        }
        if (nextSps != null && nextPps != null && (!nextSps.contentEquals(sps) || !nextPps.contentEquals(pps))) {
            sps = nextSps
            pps = nextPps
            if (!createSession(nextSps, nextPps)) return listener.onError("VideoToolbox rejected the stream parameters")
        }
        val session = session ?: return listener.onError("no H.264 parameter sets yet")
        if (size == 0) return listener.onError("empty video frame")

        val sample = ByteArray(size)
        var at = 0
        for ((from, to) in units) {
            val type = data[from].toInt() and 0x1F
            if (type == NAL_SPS || type == NAL_PPS) continue
            val length = to - from
            sample[at] = (length ushr 24).toByte()
            sample[at + 1] = (length ushr 16).toByte()
            sample[at + 2] = (length ushr 8).toByte()
            sample[at + 3] = length.toByte()
            data.copyInto(sample, at + 4, from, to)
            at += 4 + length
        }

        memScoped {
            val block = alloc<CMBlockBufferRefVar>()
            if (CMBlockBufferCreateWithMemoryBlock(null, null, size.convert(), null, null, 0u, size.convert(), 0u, block.ptr) != 0) {
                return listener.onError("could not allocate a video buffer")
            }
            sample.usePinned { CMBlockBufferReplaceDataBytes(it.addressOf(0), block.value, 0u, size.convert()) }
            val buffer = alloc<CMSampleBufferRefVar>()
            val sizes = alloc<ULongVar>().apply { value = size.convert() }
            val status = CMSampleBufferCreateReady(null, block.value, format, 1, 0, null, 1, sizes.ptr.reinterpret(), buffer.ptr)
            CFRelease(block.value)
            if (status != 0) return listener.onError("could not wrap a video frame ($status)")
            pending.incrementAndGet()
            val flags = alloc<VTDecodeInfoFlagsVar>()
            val tag = ((frameId.toLong() and 0xFFFFFFFFL) + 1).toCPointer<CPointed>()
            val result = VTDecompressionSessionDecodeFrame(session, buffer.value, 0u, tag, flags.ptr)
            CFRelease(buffer.value)
            if (result != 0) {
                pending.decrementAndGet()
                listener.onError("VideoToolbox could not decode a frame ($result)")
            }
        }
    }

    private fun createSession(sps: ByteArray, pps: ByteArray): Boolean {
        dropSession()
        return memScoped {
            val description = alloc<CMFormatDescriptionRefVar>()
            val created = sps.usePinned { s ->
                pps.usePinned { p ->
                    val sets = allocArrayOf(s.addressOf(0).reinterpret<UByteVar>(), p.addressOf(0).reinterpret<UByteVar>())
                    val lengths = allocArray<ULongVar>(2).also {
                        it[0] = sps.size.convert()
                        it[1] = pps.size.convert()
                    }
                    CMVideoFormatDescriptionCreateFromH264ParameterSets(null, 2u, sets.reinterpret(), lengths.reinterpret(), 4, description.ptr)
                }
            }
            if (created != 0) return@memScoped false
            format = description.value

            val attributes = CFDictionaryCreateMutable(null, 1, null, null)
            val pixelFormat = alloc<IntVar>().apply { value = kCVPixelFormatType_32BGRA.toInt() }
            val number = CFNumberCreate(null, kCFNumberSInt32Type, pixelFormat.ptr)
            CFDictionarySetValue(attributes, kCVPixelBufferPixelFormatTypeKey, number)

            val callback = alloc<VTDecompressionOutputCallbackRecord>().apply {
                decompressionOutputCallback = staticCFunction(::onDecoded)
                decompressionOutputRefCon = self.asCPointer()
            }
            val out = alloc<VTDecompressionSessionRefVar>()
            val status = VTDecompressionSessionCreate(null, format, null, attributes, callback.ptr, out.ptr)
            CFRelease(number)
            CFRelease(attributes)
            if (status != 0) return@memScoped false
            session = out.value
            true
        }
    }

    private fun dropSession() {
        session?.let {
            VTDecompressionSessionInvalidate(it)
            CFRelease(it)
        }
        session = null
        format?.let { CFRelease(it) }
        format = null
    }

    override fun close() {
        if (closed) return
        closed = true
        dropSession()
        self.dispose()
    }
}

private fun onDecoded(
    refCon: COpaquePointer?,
    frameRefCon: COpaquePointer?,
    status: Int,
    @Suppress("UNUSED_PARAMETER") infoFlags: UInt,
    image: CVImageBufferRef?,
    @Suppress("UNUSED_PARAMETER") pts: kotlinx.cinterop.CValue<platform.CoreMedia.CMTime>,
    @Suppress("UNUSED_PARAMETER") duration: kotlinx.cinterop.CValue<platform.CoreMedia.CMTime>,
) {
    val decoder = refCon?.asStableRef<ToolboxDecoder>()?.get() ?: return
    decoder.pending.decrementAndGet()
    val frameId = (frameRefCon.toLong() - 1).toInt()
    if (status != 0 || image == null) return decoder.listener.onError("VideoToolbox failed to decode a frame ($status)")
    CVPixelBufferRetain(image)
    decoder.listener.onFrame(frameId, PixelBufferFrame(image))
}

private class PixelBufferFrame(private val buffer: CVImageBufferRef) : DecodedFrame {
    override val width: Int = CVPixelBufferGetWidth(buffer).toInt()
    override val height: Int = CVPixelBufferGetHeight(buffer).toInt()

    override fun copyTo(target: IntArray, targetWidth: Int, x: Int, y: Int, width: Int, height: Int) {
        CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly)
        try {
            val base = CVPixelBufferGetBaseAddress(buffer)?.reinterpret<ByteVar>() ?: return
            val rowBytes = CVPixelBufferGetBytesPerRow(buffer).toLong()
            for (row in 0 until height) {
                val source = (base + (y + row) * rowBytes + x * 4L)!!.reinterpret<IntVar>()
                var out = (y + row) * targetWidth + x
                for (column in 0 until width) {
                    val bgra = source[column]
                    target[out++] = (bgra and 0xFF00FF00.toInt()) or ((bgra and 0xFF) shl 16) or ((bgra ushr 16) and 0xFF)
                }
            }
        } finally {
            CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly)
        }
    }

    override fun release() = CVPixelBufferRelease(buffer)
}

private fun nalUnits(data: ByteArray, offset: Int): List<Pair<Int, Int>> {
    val starts = ArrayList<Int>()
    var i = offset
    while (i + 3 <= data.size) {
        if (data[i].toInt() == 0 && data[i + 1].toInt() == 0) {
            if (data[i + 2].toInt() == 1) {
                starts += i + 3
                i += 3
                continue
            }
            if (i + 4 <= data.size && data[i + 2].toInt() == 0 && data[i + 3].toInt() == 1) {
                starts += i + 4
                i += 4
                continue
            }
        }
        i++
    }
    val units = ArrayList<Pair<Int, Int>>(starts.size)
    for ((index, start) in starts.withIndex()) {
        var end = if (index + 1 < starts.size) starts[index + 1] - 3 else data.size
        if (index + 1 < starts.size && end > start && data[end - 1].toInt() == 0) end--
        if (end > start) units += start to end
    }
    return units
}
