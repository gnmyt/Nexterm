@file:OptIn(ExperimentalForeignApi::class, BetaInteropApi::class)

package dev.gnm.nexterm.display

import kotlinx.cinterop.BetaInteropApi
import kotlinx.cinterop.ExperimentalForeignApi
import kotlinx.cinterop.addressOf
import kotlinx.cinterop.alloc
import kotlinx.cinterop.convert
import kotlinx.cinterop.get
import kotlinx.cinterop.memScoped
import kotlinx.cinterop.ptr
import kotlinx.cinterop.set
import kotlinx.cinterop.usePinned
import platform.AVFAudio.AVAudioCompressedBuffer
import platform.AVFAudio.AVAudioConverter
import platform.AVFAudio.AVAudioConverterInputStatus_HaveData
import platform.AVFAudio.AVAudioConverterInputStatus_NoDataNow
import platform.AVFAudio.AVAudioEngine
import platform.AVFAudio.AVAudioFormat
import platform.AVFAudio.AVAudioPCMBuffer
import platform.AVFAudio.AVAudioPCMFormatFloat32
import platform.AVFAudio.AVAudioPlayerNode
import platform.AVFAudio.AVAudioSession
import platform.AVFAudio.AVAudioSessionCategoryOptionMixWithOthers
import platform.AVFAudio.AVAudioSessionCategoryPlayback
import platform.AVFAudio.setActive
import platform.CoreAudioTypes.AudioStreamBasicDescription
import platform.CoreAudioTypes.kAudioFormatOpus
import platform.darwin.dispatch_async
import platform.darwin.dispatch_queue_create
import platform.posix.memcpy
import kotlin.concurrent.AtomicInt

private const val RATE = 48_000.0
private const val CHANNELS = 2u
private const val FRAMES_PER_PACKET = 960u
private const val MAX_FRAMES = 5_760u
private const val MAX_AHEAD_FRAMES = 24_000

internal actual fun createAudioPlayer(): AudioPlayer? = try {
    OpusPlayer()
} catch (_: Throwable) {
    null
}

private class OpusPlayer : AudioPlayer {
    private val queue = dispatch_queue_create("dev.gnm.nexterm.audio", null)
    private val engine = AVAudioEngine()
    private val node = AVAudioPlayerNode()
    private val output = AVAudioFormat(commonFormat = AVAudioPCMFormatFloat32, sampleRate = RATE, channels = CHANNELS, interleaved = false)
    private val input: AVAudioFormat = memScoped {
        val description = alloc<AudioStreamBasicDescription>().apply {
            mSampleRate = RATE
            mFormatID = kAudioFormatOpus
            mChannelsPerFrame = CHANNELS
            mFramesPerPacket = FRAMES_PER_PACKET
        }
        AVAudioFormat(streamDescription = description.ptr) ?: error("Opus is not supported")
    }
    private val converter = AVAudioConverter(fromFormat = input, toFormat = output) ?: error("no Opus converter")
    private val queued = AtomicInt(0)
    private var closed = false

    init {
        val session = AVAudioSession.sharedInstance()
        session.setCategory(AVAudioSessionCategoryPlayback, AVAudioSessionCategoryOptionMixWithOthers, null)
        session.setActive(true, null)
        engine.attachNode(node)
        engine.connect(node, engine.mainMixerNode, output)
        if (!engine.startAndReturnError(null)) error("audio engine did not start")
        node.play()
    }

    override fun push(time: Long, packet: ByteArray) {
        dispatch_async(queue) { if (!closed) decode(packet) }
    }

    private fun decode(packet: ByteArray) {
        if (packet.isEmpty()) return
        val compressed = AVAudioCompressedBuffer(format = input, packetCapacity = 1u, maximumPacketSize = packet.size.convert())
        packet.usePinned { memcpy(compressed.data, it.addressOf(0), packet.size.convert()) }
        compressed.byteLength = packet.size.convert()
        compressed.packetCount = 1u
        compressed.packetDescriptions?.get(0)?.apply {
            mStartOffset = 0
            mVariableFramesInPacket = 0u
            mDataByteSize = packet.size.convert()
        }
        val pcm = AVAudioPCMBuffer(pCMFormat = output, frameCapacity = MAX_FRAMES) ?: return
        var given = false
        converter.convertToBuffer(pcm, null) { _, status ->
            if (given) {
                status?.set(0, AVAudioConverterInputStatus_NoDataNow)
                null
            } else {
                given = true
                status?.set(0, AVAudioConverterInputStatus_HaveData)
                compressed
            }
        }
        val frames = pcm.frameLength.toInt()
        if (frames == 0 || queued.value > MAX_AHEAD_FRAMES) return
        queued.addAndGet(frames)
        node.scheduleBuffer(pcm) { queued.addAndGet(-frames) }
    }

    override fun close() {
        dispatch_async(queue) {
            if (closed) return@dispatch_async
            closed = true
            node.stop()
            engine.stop()
        }
    }
}
