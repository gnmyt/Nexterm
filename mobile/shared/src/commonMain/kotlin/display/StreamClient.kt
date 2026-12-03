package dev.gnm.nexterm.display

import dev.gnm.nexterm.session.BrowserControl
import dev.gnm.nexterm.session.ConnectionState
import dev.gnm.nexterm.session.ReconnectingSocket
import io.ktor.client.HttpClient
import io.ktor.client.plugins.websocket.DefaultClientWebSocketSession
import io.ktor.websocket.Frame
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import kotlin.concurrent.Volatile
import kotlin.time.TimeSource

internal class StreamClient(
    http: HttpClient,
    url: () -> String,
    userAgent: String,
    private val scope: CoroutineScope,
    private val display: DisplayState,
    private val browser: BrowserControl?,
    onEnded: () -> Unit,
    onLost: (Boolean) -> Unit,
) {
    private val worker = Dispatchers.Default.limitedParallelism(1)
    private val clock = TimeSource.Monotonic.markNow()

    @Volatile
    private var connection: DefaultClientWebSocketSession? = null
    @Volatile
    private var requestedWidth = 0
    @Volatile
    private var requestedHeight = 0
    @Volatile
    private var visible = true
    @Volatile
    private var shown = true
    @Volatile
    private var foreground = true
    private var started = false
    private var pointerSeq = 0
    private var buttons = 0

    private var reader = Wire.Reader(::handleFrame)
    private var decoder: VideoDecoder? = null
    private var codec: ServerMessage.Config? = null
    private var awaitingKey = true
    private var decoderFailures = 0
    private var firstFrame = false
    private var patchOpen = false
    private var patchPicture: PatchPicture? = null
    private val receivedAt = HashMap<Int, Received>()
    private var regionSent = 0
    private var regionDone = 0
    private var regionArea: Region? = null
    private val heldPatches = ArrayDeque<HeldPatch>()
    private var streamError: String? = null
    private var audio: AudioPlayer? = null
    private var audioFailed = false
    private var clipboardAck: CompletableDeferred<Unit>? = null
    private var resizeJob: Job? = null
    private var currentDecoder: Any? = null

    private class Received(val at: Long, val region: Region?)
    private class HeldPatch(val body: ByteArray, val frameId: Int, val after: Int)

    private val socket = ReconnectingSocket(
        http, url, userAgent, scope,
        onOpen = {
            val ws = this
            withContext(worker) { opened(ws) }
        },
        onFrame = { frame ->
            if (frame is Frame.Binary) withContext(worker) {
                try {
                    reader.push(frame.data)
                } catch (e: Exception) {
                    fail(e.message ?: "The stream could not be read")
                }
            }
        },
        onDown = { message ->
            connection = null
            scope.launch(worker) {
                val reason = streamError ?: message
                teardown()
                if (reason != null) display.setError(reason)
            }
        },
        onEnded = onEnded,
        onLost = onLost,
    )

    val state: StateFlow<ConnectionState> get() = socket.state

    init {
        browser?.send = ::sendBrowserCommand
    }

    private fun now() = clock.elapsedNow().inWholeMicroseconds

    private fun time() = clock.elapsedNow().inWholeMilliseconds.toInt()

    fun attach(width: Int, height: Int) {
        val w = width and 3.inv()
        val h = height and 1.inv()
        if (w <= 0 || h <= 0) return
        val changed = w != requestedWidth || h != requestedHeight
        requestedWidth = w
        requestedHeight = h
        if (!started) {
            started = true
            socket.start()
        } else if (changed) {
            scope.launch(worker) { sendResize() }
        }
    }

    fun reconnect() {
        if (started) socket.reconnect()
    }

    fun close() {
        socket.close()
        connection = null
        scope.launch(worker + NonCancellable) { teardown() }
    }

    fun later(delayMillis: Long, block: () -> Unit) {
        scope.launch {
            delay(delayMillis)
            block()
        }
    }

    fun setVisible(value: Boolean) {
        shown = value
        updateVisibility()
    }

    fun setForeground(value: Boolean) {
        foreground = value
        updateVisibility()
        if (!value) scope.launch(worker) { stopAudio() }
    }

    private fun stopAudio() {
        audio?.close()
        audio = null
    }

    private fun handleAudio(body: ByteArray) {
        if (!foreground || audioFailed || body.size <= Wire.AUDIO_HEADER) return
        val player = audio ?: createAudioPlayer()?.also { audio = it } ?: run {
            audioFailed = true
            return
        }
        player.push(Wire.u64(body, 4), body.copyOfRange(Wire.AUDIO_HEADER, body.size))
    }

    private fun updateVisibility() {
        val value = shown && foreground
        if (visible == value) return
        visible = value
        scope.launch(worker) {
            awaitingKey = true
            send(StreamProto.visibility(value))
        }
    }

    private fun send(bytes: ByteArray) {
        connection?.outgoing?.trySend(Frame.Binary(true, bytes))
    }

    private val writable get() = display.canWrite.value

    fun sendKey(pressed: Boolean, keysym: Int) {
        if (writable) send(Wire.key(keysym, 0, pressed, time()))
    }

    fun sendPointer(x: Int, y: Int, wheelY: Int = 0) {
        if (writable) send(Wire.pointer(++pointerSeq, clamp16(x), clamp16(y), 0, wheelY, 0, time()))
    }

    fun sendMouse(x: Int, y: Int, left: Boolean, right: Boolean) {
        if (!writable) return
        val next = (if (left) LEFT else 0) or (if (right) RIGHT else 0)
        val changed = next xor buttons
        buttons = next
        if (changed == 0) return sendPointer(x, y)
        for ((mask, button) in listOf(LEFT to 0, RIGHT to 2)) {
            if (changed and mask != 0) send(StreamProto.button(button, next and mask != 0, clamp16(x), clamp16(y), time()))
        }
    }

    fun paste(text: String) {
        if (!writable || text.isEmpty()) return
        scope.launch(worker) {
            val ack = CompletableDeferred<Unit>()
            clipboardAck = ack
            send(StreamProto.clipboard(text))
            withTimeoutOrNull(CLIPBOARD_SYNC_MS) { ack.await() }
            if (clipboardAck === ack) clipboardAck = null
            sendKey(true, Keysym.CTRL)
            sendKey(true, KEY_V)
            delay(SHORTCUT_HOLD_MS)
            sendKey(false, KEY_V)
            sendKey(false, Keysym.CTRL)
        }
    }

    private fun sendBrowserCommand(command: String) = send(StreamProto.browserCommand(command))

    private fun sendResize() {
        if (!writable || connection == null) return
        val w = requestedWidth
        val h = requestedHeight
        send(StreamProto.resize(w, h, 100))
        resizeJob?.cancel()
        resizeJob = scope.launch(worker) {
            var attempt = 0
            while (true) {
                delay(if (attempt < SIZE_CONFIRM_ATTEMPTS) SIZE_CONFIRM_MS else SIZE_RESEND_MS)
                if (w != requestedWidth || h != requestedHeight || connection == null) return@launch
                if (display.pictureWidth == w && display.pictureHeight == h) return@launch
                if (writable) send(StreamProto.resize(w, h, 100))
                attempt++
            }
        }
    }

    private fun opened(ws: DefaultClientWebSocketSession) {
        teardown()
        reader = Wire.Reader(::handleFrame)
        streamError = null
        display.setError(null)
        connection = ws
        send(StreamProto.hello(requestedWidth, requestedHeight, 100, audio = true, patch = true))
        if (!visible) send(StreamProto.visibility(false))
    }

    private fun teardown() {
        resizeJob?.cancel()
        stopAudio()
        audioFailed = false
        clipboardAck?.complete(Unit)
        clipboardAck = null
        heldPatches.clear()
        dropDecoder()
        codec = null
        firstFrame = false
        patchOpen = false
        patchPicture = null
        awaitingKey = true
        regionSent = 0
        regionDone = 0
        regionArea = null
        buttons = 0
        display.reset()
    }

    private fun fail(message: String) {
        streamError = message
        display.setError(message)
        connection = null
        socket.stop()
        scope.launch(worker) { teardown() }
    }

    private fun handleFrame(type: Int, body: ByteArray) {
        when (type) {
            Wire.VIDEO -> handleVideo(body)
            Wire.AUDIO -> handleAudio(body)
            Wire.CONTROL -> handleControl(StreamProto.decode(body))
        }
    }

    private fun handleControl(message: ServerMessage) {
        when (message) {
            is ServerMessage.Config -> configure(message)
            is ServerMessage.Cursor -> display.setCursor(
                if (message.width > 0 && message.height > 0 && message.rgba.size >= message.width * message.height * 4)
                    DisplayCursor(imageBitmapFromRgba(message.rgba, message.width, message.height), message.hotX, message.hotY)
                else DisplayCursor(null, 0, 0),
            )
            is ServerMessage.State -> {
                val could = writable
                display.setCanWrite(message.canWrite)
                if (!could && writable) sendResize()
            }
            is ServerMessage.Event -> if (message.kind == StreamProto.EVENT_ERROR) streamError = message.message.ifEmpty { "The connection failed" }
            is ServerMessage.Browser -> browser?.handle(message.json)
            is ServerMessage.DriveRequest -> send(StreamProto.driveUnsupported(message.id))
            is ServerMessage.Clipboard -> if (message.mime == "text/plain") display.setRemoteClipboard(message.text)
            ServerMessage.ClipboardAck -> clipboardAck?.complete(Unit)
            ServerMessage.Other -> Unit
        }
    }

    private fun configure(config: ServerMessage.Config) {
        codec = config
        patchOpen = false
        awaitingKey = true
        decoderFailures = 0
        resetDecoder()
    }

    private fun dropDecoder() {
        currentDecoder = null
        decoder?.close()
        decoder = null
        for (id in receivedAt.keys) send(Wire.ack(id, 0))
        receivedAt.clear()
        regionDone = regionSent
        releasePatches()
    }

    private fun resetDecoder() {
        dropDecoder()
        val config = codec ?: return
        val generation = Any()
        currentDecoder = generation
        decoder = createVideoDecoder(config.codec, config.width, config.height, object : VideoDecoderListener {
            override fun onFrame(frameId: Int, frame: DecodedFrame) {
                scope.launch(worker, CoroutineStart.ATOMIC) {
                    if (currentDecoder !== generation) frame.release()
                    else present(frameId, frame)
                }
            }

            override fun onError(message: String) {
                scope.launch(worker) { if (currentDecoder === generation) decoderFailed(message) }
            }
        })
        if (decoder == null) fail("This device cannot show ${config.codec} video")
    }

    private fun decoderFailed(message: String) {
        awaitingKey = true
        if (++decoderFailures > DECODER_RETRIES) {
            dropDecoder()
            fail("The video decoder failed: $message")
            return
        }
        resetDecoder()
        send(StreamProto.keyframeRequest())
    }

    private fun handleVideo(body: ByteArray) {
        if (body.size < Wire.VIDEO_HEADER) return
        val flags = body[1].toInt() and 0xFF
        val key = flags and Wire.VIDEO_KEY != 0
        val frameId = Wire.u32(body, 4)
        if (body[2].toInt() and 0xFF == Wire.CODEC_PATCH) return handlePatch(body, frameId, held = false)

        var region: Region? = null
        var header = Wire.VIDEO_HEADER
        if (flags and Wire.VIDEO_REGION != 0) {
            if (body.size < Wire.VIDEO_HEADER + Wire.REGION_HEADER) return
            region = Region(Wire.u16(body, 16), Wire.u16(body, 18), Wire.u16(body, 20), Wire.u16(body, 22))
            header += Wire.REGION_HEADER
        }
        if (region == null) patchOpen = false

        val decoder = decoder
        if (decoder == null || (awaitingKey && !key)) return send(Wire.ack(frameId, 0))
        if (decoder.queueSize > DECODE_QUEUE_LIMIT) {
            awaitingKey = true
            send(Wire.ack(frameId, 0))
            return send(StreamProto.keyframeRequest())
        }
        awaitingKey = false
        receivedAt[frameId] = Received(now(), region)
        if (region != null) {
            regionSent++
            val a = regionArea
            regionArea = if (a == null) region else {
                val x = minOf(a.x, region.x)
                val y = minOf(a.y, region.y)
                Region(x, y, maxOf(a.x + a.w, region.x + region.w) - x, maxOf(a.y + a.h, region.y + region.h) - y)
            }
        }
        decoder.decode(body, header, key, frameId)
    }

    private fun present(frameId: Int, frame: DecodedFrame) {
        decoderFailures = 0
        val received = receivedAt.remove(frameId)
        val region = received?.region
        val config = codec
        try {
            display.paintFrame(frame, region, config?.width ?: frame.width, config?.height ?: frame.height)
        } finally {
            frame.release()
        }
        if (region != null) regionDone = minOf(regionSent, regionDone + 1)
        send(Wire.ack(frameId, if (received != null) now() - received.at else 0))
        if (!firstFrame) {
            firstFrame = true
            display.setHasFrame(true)
        }
        if (region != null) releasePatches()
    }

    private fun handlePatch(body: ByteArray, frameId: Int, held: Boolean) {
        val area = regionArea
        if (!held && (heldPatches.isNotEmpty() || (regionDone < regionSent && area != null &&
                PatchPicture.touches(body, Wire.VIDEO_HEADER, area.x, area.y, area.w, area.h)))) {
            heldPatches.addLast(HeldPatch(body, frameId, regionSent))
            return
        }
        val received = now()
        val done = { send(Wire.ack(frameId, now() - received)) }
        if (body[1].toInt() and Wire.VIDEO_PATCH_FIRST != 0) {
            if (!firstFrame || awaitingKey) {
                send(StreamProto.keyframeRequest())
                return done()
            }
            patchOpen = true
            val w = display.pictureWidth
            val h = display.pictureHeight
            if (patchPicture?.width != w || patchPicture?.height != h) patchPicture = PatchPicture(w, h)
        }
        val picture = patchPicture
        if (!patchOpen || picture == null) return done()
        try {
            picture.apply(body, Wire.VIDEO_HEADER, display::paintPixels)
        } catch (e: Exception) {
            patchOpen = false
            send(StreamProto.keyframeRequest())
        }
        done()
    }

    private fun releasePatches() {
        if (regionDone >= regionSent) regionArea = null
        while (heldPatches.isNotEmpty() && heldPatches.first().after <= regionDone) {
            val patch = heldPatches.removeFirst()
            handlePatch(patch.body, patch.frameId, held = true)
        }
    }

    private companion object {
        const val LEFT = 1
        const val RIGHT = 4
        const val DECODE_QUEUE_LIMIT = 8
        const val DECODER_RETRIES = 3
        const val SIZE_CONFIRM_ATTEMPTS = 6
        const val SIZE_CONFIRM_MS = 500L
        const val SIZE_RESEND_MS = 5_000L
        const val CLIPBOARD_SYNC_MS = 1_000L
        const val SHORTCUT_HOLD_MS = 50L
        const val KEY_V = 0x76

        fun clamp16(value: Int) = value.coerceIn(0, 0xFFFF)
    }
}
