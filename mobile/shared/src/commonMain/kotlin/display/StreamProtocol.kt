package dev.gnm.nexterm.display

internal object Wire {
    const val VIDEO = 0x01
    const val CONTROL = 0x02
    const val AUDIO = 0x04
    const val AUDIO_HEADER = 12
    const val ACK = 0x10
    const val POINTER = 0x11
    const val KEY = 0x13

    const val VIDEO_KEY = 0x01
    const val VIDEO_PATCH_FIRST = 0x08
    const val VIDEO_REGION = 0x20
    const val CODEC_PATCH = 0xFF
    const val VIDEO_HEADER = 16
    const val REGION_HEADER = 8

    private const val PREFIX = 5
    private const val MAX_FRAME = 16 shl 20

    private fun frame(type: Int, bodySize: Int): ByteArray = ByteArray(PREFIX + bodySize).also {
        putInt(it, 0, bodySize + 1)
        it[4] = type.toByte()
    }

    fun wrap(type: Int, body: ByteArray): ByteArray = frame(type, body.size).also { body.copyInto(it, PREFIX) }

    fun ack(frameId: Int, delayUs: Long): ByteArray = frame(ACK, 8).also {
        putInt(it, 5, frameId)
        putInt(it, 9, delayUs.coerceIn(0L, 0xFFFFFFFFL).toInt())
    }

    fun key(keysym: Int, scancode: Int, pressed: Boolean, time: Int): ByteArray = frame(KEY, 12).also {
        putInt(it, 5, keysym)
        putShort(it, 9, scancode)
        it[11] = if (pressed) 1 else 0
        putInt(it, 13, time)
    }

    fun pointer(seq: Int, x: Int, y: Int, wheelX: Int, wheelY: Int, monitor: Int, time: Int): ByteArray = frame(POINTER, 16).also {
        putShort(it, 5, seq)
        putShort(it, 7, x)
        putShort(it, 9, y)
        putShort(it, 11, wheelX)
        putShort(it, 13, wheelY)
        it[15] = monitor.toByte()
        putInt(it, 17, time)
    }

    fun u16(b: ByteArray, at: Int): Int = (b[at].toInt() and 0xFF) or ((b[at + 1].toInt() and 0xFF) shl 8)

    fun u32(b: ByteArray, at: Int): Int = u16(b, at) or (u16(b, at + 2) shl 16)

    fun u64(b: ByteArray, at: Int): Long = (u32(b, at).toLong() and 0xFFFFFFFFL) or (u32(b, at + 4).toLong() shl 32)

    private fun putShort(b: ByteArray, at: Int, value: Int) {
        b[at] = value.toByte()
        b[at + 1] = (value shr 8).toByte()
    }

    private fun putInt(b: ByteArray, at: Int, value: Int) {
        putShort(b, at, value)
        putShort(b, at + 2, value shr 16)
    }

    class Reader(private val onFrame: (type: Int, body: ByteArray) -> Unit) {
        private var pending = ByteArray(0)
        private var pendingSize = 0

        fun push(chunk: ByteArray) {
            val data: ByteArray
            val size: Int
            if (pendingSize > 0) {
                if (pending.size < pendingSize + chunk.size) pending = pending.copyOf(maxOf(pendingSize + chunk.size, pending.size * 2))
                chunk.copyInto(pending, pendingSize)
                data = pending
                size = pendingSize + chunk.size
            } else {
                data = chunk
                size = chunk.size
            }
            var at = 0
            while (size - at >= 4) {
                val length = u32(data, at)
                if (length < 1 || length > MAX_FRAME) throw IllegalStateException("Invalid stream frame length $length")
                if (size - at < 4 + length) break
                onFrame(data[at + 4].toInt() and 0xFF, data.copyOfRange(at + PREFIX, at + 4 + length))
                at += 4 + length
            }
            val rest = size - at
            if (rest > 0 && (data !== pending || at > 0)) {
                if (pending.size < rest) pending = ByteArray(maxOf(rest, 64 * 1024))
                data.copyInto(pending, 0, at, size)
            }
            pendingSize = rest
        }
    }
}

internal sealed interface ServerMessage {
    class Config(val codec: String, val width: Int, val height: Int, val encoder: String?) : ServerMessage
    class Cursor(val width: Int, val height: Int, val hotX: Int, val hotY: Int, val rgba: ByteArray) : ServerMessage
    class State(val canWrite: Boolean, val active: Boolean, val viewers: Int) : ServerMessage
    class Event(val kind: Int, val code: Int, val message: String) : ServerMessage
    class Browser(val json: String) : ServerMessage
    class Clipboard(val mime: String, val text: String) : ServerMessage
    data object ClipboardAck : ServerMessage
    class DriveRequest(val id: Int) : ServerMessage
    data object Other : ServerMessage
}

internal object StreamProto {
    const val EVENT_ERROR = 0

    private const val HELLO = 1
    private const val BUTTON = 3
    private const val RESIZE = 4
    private const val KEYFRAME_REQUEST = 6
    private const val BROWSER_COMMAND = 7
    private const val VISIBILITY = 8
    private const val CLIPBOARD = 9
    private const val DRIVE_RESPONSE = 11

    private const val S_CONFIG = 1
    private const val S_CURSOR = 2
    private const val S_STATE = 3
    private const val S_EVENT = 5
    private const val S_BROWSER = 6
    private const val S_CLIPBOARD = 7
    private const val S_CLIPBOARD_ACK = 8
    private const val S_DRIVE_REQUEST = 10

    private const val DRIVE_UNSUPPORTED = 8

    private inline fun message(type: Int, size: Int = 64, payload: FbBuilder.() -> Int): ByteArray {
        val b = FbBuilder(size)
        val offset = b.payload()
        b.startTable(2)
        b.addOffset(1, offset)
        b.addU8(0, type)
        return Wire.wrap(Wire.CONTROL, b.finish(b.endTable()))
    }

    fun hello(width: Int, height: Int, scale: Int, audio: Boolean, patch: Boolean) = message(HELLO) {
        startTable(6)
        addU16(0, width)
        addU16(1, height)
        addU16(2, scale, 100)
        addBool(3, audio, false)
        addBool(5, patch, false)
        endTable()
    }

    fun button(button: Int, pressed: Boolean, x: Int, y: Int, time: Int) = message(BUTTON) {
        startTable(6)
        addU32(5, time)
        addU16(3, x)
        addU16(4, y)
        addU8(1, button)
        addBool(2, pressed, false)
        endTable()
    }

    fun resize(width: Int, height: Int, scale: Int) = message(RESIZE) {
        startTable(4)
        addU16(1, width)
        addU16(2, height)
        addU16(3, scale, 100)
        endTable()
    }

    fun keyframeRequest() = message(KEYFRAME_REQUEST) {
        startTable(1)
        endTable()
    }

    fun visibility(visible: Boolean) = message(VISIBILITY) {
        startTable(1)
        addBool(0, visible, true)
        endTable()
    }

    fun browserCommand(command: String) = message(BROWSER_COMMAND, 64 + command.length * 3) {
        val text = createString(command)
        startTable(1)
        addOffset(0, text)
        endTable()
    }

    fun clipboard(text: String): ByteArray {
        val bytes = text.encodeToByteArray()
        return message(CLIPBOARD, 64 + bytes.size) {
            val data = createBytes(bytes)
            val mime = createString("text/plain")
            startTable(2)
            addOffset(0, mime)
            addOffset(1, data)
            endTable()
        }
    }

    fun driveUnsupported(id: Int) = message(DRIVE_RESPONSE) {
        startTable(7)
        addU32(0, id)
        addU8(1, DRIVE_UNSUPPORTED)
        endTable()
    }

    fun decode(body: ByteArray): ServerMessage {
        val root = FbTable.root(body)
        val payload = root.table(1) ?: return ServerMessage.Other
        return when (root.u8(0)) {
            S_CONFIG -> ServerMessage.Config(payload.string(2) ?: "avc1.42e01f", payload.u16(3), payload.u16(4), payload.string(5))
            S_CURSOR -> ServerMessage.Cursor(payload.u16(0), payload.u16(1), payload.u16(2), payload.u16(3), payload.bytes(4) ?: ByteArray(0))
            S_STATE -> ServerMessage.State(payload.bool(0), payload.bool(1), payload.u16(2))
            S_EVENT -> ServerMessage.Event(payload.u8(0), payload.u16(1), payload.string(2) ?: "")
            S_BROWSER -> ServerMessage.Browser(payload.string(0) ?: "")
            S_CLIPBOARD -> ServerMessage.Clipboard(payload.string(0) ?: "text/plain", payload.bytes(1)?.decodeToString() ?: "")
            S_CLIPBOARD_ACK -> ServerMessage.ClipboardAck
            S_DRIVE_REQUEST -> ServerMessage.DriveRequest(payload.u32(0).toInt())
            else -> ServerMessage.Other
        }
    }
}
