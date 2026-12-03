package dev.gnm.nexterm.display

internal class FbBuilder(initialSize: Int = 64) {
    private var buf = ByteArray(initialSize.coerceAtLeast(16))
    private var space = buf.size
    private var minAlign = 1
    private var vtable = IntArray(0)
    private var objectStart = 0

    private fun offset() = buf.size - space

    private fun grow(needed: Int) {
        while (space < needed) {
            val old = buf.size
            val next = ByteArray(old * 2)
            buf.copyInto(next, old)
            buf = next
            space += old
        }
    }

    private fun prep(size: Int, additional: Int) {
        if (size > minAlign) minAlign = size
        val padding = (-(offset() + additional)) and (size - 1)
        grow(padding + size + additional)
        repeat(padding) { buf[--space] = 0 }
    }

    private fun put8(value: Int) {
        buf[--space] = value.toByte()
    }

    private fun put16(value: Int) {
        space -= 2
        buf[space] = value.toByte()
        buf[space + 1] = (value shr 8).toByte()
    }

    private fun put32(value: Int) {
        space -= 4
        writeInt(space, value)
    }

    private fun writeInt(at: Int, value: Int) {
        buf[at] = value.toByte()
        buf[at + 1] = (value shr 8).toByte()
        buf[at + 2] = (value shr 16).toByte()
        buf[at + 3] = (value shr 24).toByte()
    }

    fun startTable(fields: Int) {
        vtable = IntArray(fields)
        objectStart = offset()
    }

    private fun slot(id: Int) {
        vtable[id] = offset()
    }

    fun addBool(id: Int, value: Boolean, default: Boolean) {
        if (value != default) addU8(id, if (value) 1 else 0, -1)
    }

    fun addU8(id: Int, value: Int, default: Int = 0) {
        if (value == default) return
        prep(1, 0)
        put8(value)
        slot(id)
    }

    fun addU16(id: Int, value: Int, default: Int = 0) {
        if (value == default) return
        prep(2, 0)
        put16(value)
        slot(id)
    }

    fun addU32(id: Int, value: Int, default: Int = 0) {
        if (value == default) return
        prep(4, 0)
        put32(value)
        slot(id)
    }

    fun addOffset(id: Int, target: Int) {
        if (target == 0) return
        prep(4, 0)
        put32(offset() - target + 4)
        slot(id)
    }

    fun endTable(): Int {
        prep(4, 0)
        put32(0)
        val objectOffset = offset()
        var used = vtable.size
        while (used > 0 && vtable[used - 1] == 0) used--
        for (i in used - 1 downTo 0) {
            prep(2, 0)
            put16(if (vtable[i] != 0) objectOffset - vtable[i] else 0)
        }
        prep(2, 0)
        put16(objectOffset - objectStart)
        prep(2, 0)
        put16((used + 2) * 2)
        writeInt(buf.size - objectOffset, offset() - objectOffset)
        return objectOffset
    }

    fun createString(text: String): Int = createBytes(text.encodeToByteArray(), terminate = true)

    fun createBytes(bytes: ByteArray, terminate: Boolean = false): Int {
        val extra = if (terminate) 1 else 0
        prep(4, bytes.size + extra)
        if (terminate) put8(0)
        space -= bytes.size
        bytes.copyInto(buf, space)
        put32(bytes.size)
        return offset()
    }

    fun finish(root: Int): ByteArray {
        prep(minAlign, 4)
        prep(4, 0)
        put32(offset() - root + 4)
        return buf.copyOfRange(space, buf.size)
    }
}

internal class FbTable(private val buf: ByteArray, private val pos: Int) {
    private val vtable = pos - Wire.u32(buf, pos)
    private val vtableSize = Wire.u16(buf, vtable)

    private fun field(id: Int): Int {
        val at = 4 + id * 2
        return if (at < vtableSize) Wire.u16(buf, vtable + at) else 0
    }

    fun bool(id: Int, default: Boolean = false): Boolean = field(id).let { if (it == 0) default else buf[pos + it].toInt() != 0 }

    fun u8(id: Int, default: Int = 0): Int = field(id).let { if (it == 0) default else buf[pos + it].toInt() and 0xFF }

    fun u16(id: Int, default: Int = 0): Int = field(id).let { if (it == 0) default else Wire.u16(buf, pos + it) }

    fun u32(id: Int): Long = field(id).let { if (it == 0) 0L else Wire.u32(buf, pos + it).toLong() and 0xFFFFFFFFL }

    fun table(id: Int): FbTable? = target(id)?.let { FbTable(buf, it) }

    fun bytes(id: Int): ByteArray? = target(id)?.let { val length = Wire.u32(buf, it); buf.copyOfRange(it + 4, it + 4 + length) }

    fun string(id: Int): String? = target(id)?.let { val length = Wire.u32(buf, it); buf.decodeToString(it + 4, it + 4 + length) }

    private fun target(id: Int): Int? {
        val at = field(id)
        if (at == 0) return null
        val p = pos + at
        return p + Wire.u32(buf, p)
    }

    companion object {
        fun root(buf: ByteArray): FbTable = FbTable(buf, Wire.u32(buf, 0))
    }
}
