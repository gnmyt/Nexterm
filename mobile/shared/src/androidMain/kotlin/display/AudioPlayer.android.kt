package dev.gnm.nexterm.display

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.media.MediaCodec
import android.media.MediaFormat
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.Executors

private const val OPUS = "audio/opus"
private const val RATE = 48_000
private const val CHANNELS = 2
private const val FRAME_BYTES = CHANNELS * 2
private const val LEAD_FRAMES = RATE * 8 / 100
private const val MAX_AHEAD_FRAMES = RATE / 2
private const val SEEK_PREROLL_NS = 80_000_000L

internal actual fun createAudioPlayer(): AudioPlayer? = try {
    OpusPlayer()
} catch (_: Exception) {
    null
}

private class OpusPlayer : AudioPlayer {
    private val executor = Executors.newSingleThreadExecutor { Thread(it, "nexterm-audio") }
    private val track = AudioTrack.Builder()
        .setAudioAttributes(AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
        .setAudioFormat(AudioFormat.Builder().setSampleRate(RATE).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
        .setBufferSizeInBytes(maxOf(AudioTrack.getMinBufferSize(RATE, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT), MAX_AHEAD_FRAMES * FRAME_BYTES))
        .setTransferMode(AudioTrack.MODE_STREAM)
        .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
        .build()
    private val codec = try {
        MediaCodec.createDecoderByType(OPUS).apply {
            configure(MediaFormat.createAudioFormat(OPUS, RATE, CHANNELS).apply {
                setByteBuffer("csd-0", ByteBuffer.wrap(opusHead()))
                setByteBuffer("csd-1", nanos(0))
                setByteBuffer("csd-2", nanos(SEEK_PREROLL_NS))
            }, null, null, 0)
            start()
        }
    } catch (e: Exception) {
        track.release()
        throw e
    }
    private val info = MediaCodec.BufferInfo()
    private var written = 0L
    private var playing = false
    @Volatile
    private var closed = false

    override fun push(time: Long, packet: ByteArray) {
        if (closed) return
        executor.execute { if (!closed) decode(time, packet) }
    }

    private fun decode(time: Long, packet: ByteArray) {
        try {
            val index = codec.dequeueInputBuffer(10_000)
            if (index >= 0) {
                val buffer = codec.getInputBuffer(index) ?: return
                buffer.clear()
                buffer.put(packet)
                codec.queueInputBuffer(index, 0, packet.size, time * 1_000_000 / RATE, 0)
            }
            while (true) {
                val out = codec.dequeueOutputBuffer(info, 0)
                if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) continue
                if (out < 0) break
                val buffer = codec.getOutputBuffer(out)
                if (buffer != null && info.size > 0) {
                    val pcm = ByteArray(info.size)
                    buffer.position(info.offset)
                    buffer.get(pcm)
                    play(pcm)
                }
                codec.releaseOutputBuffer(out, false)
            }
        } catch (_: IllegalStateException) {
        }
    }

    private fun play(pcm: ByteArray) {
        val queued = written - (track.playbackHeadPosition.toLong() and 0xFFFFFFFFL)
        if (playing && queued > MAX_AHEAD_FRAMES) return
        val count = track.write(pcm, 0, pcm.size, AudioTrack.WRITE_NON_BLOCKING)
        if (count > 0) written += count / FRAME_BYTES
        if (!playing && written >= LEAD_FRAMES) {
            track.play()
            playing = true
        }
    }

    override fun close() {
        if (closed) return
        closed = true
        executor.execute {
            try {
                codec.stop()
            } catch (_: IllegalStateException) {
            }
            codec.release()
            try {
                track.stop()
            } catch (_: IllegalStateException) {
            }
            track.release()
        }
        executor.shutdown()
    }
}

private fun opusHead(): ByteArray = ByteBuffer.allocate(19).order(ByteOrder.LITTLE_ENDIAN).apply {
    put("OpusHead".encodeToByteArray())
    put(1)
    put(CHANNELS.toByte())
    putShort(0)
    putInt(RATE)
    putShort(0)
    put(0)
}.array()

private fun nanos(value: Long): ByteBuffer = ByteBuffer.allocate(8).order(ByteOrder.nativeOrder()).putLong(value).apply { flip() }
