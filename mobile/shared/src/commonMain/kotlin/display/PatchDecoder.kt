package dev.gnm.nexterm.display

internal class PatchException(message: String) : Exception(message)

private const val FLAG_HISTORY = 1
private const val FLAG_STORED = 2
private const val FLAG_SHIFT = 4
private const val FLAG_RESET = 8
private const val FLAG_COPY = 16
private const val T1_BITS = 16
private const val T2_BITS = 18
private const val PALETTE_BITS = 10
private const val PALETTE = 1 shl PALETTE_BITS
private const val PROB_BITS = 12
private const val PROB_ONE = 1 shl PROB_BITS
private const val PROB_SHIFT = 4
private const val OLD_RUN_AFTER = 4
private const val P_OLD = 0
private const val P_HIT = P_OLD + 8
private const val P_NEAR = P_HIT + 8
private const val P_FLAT = P_NEAR + 8
private const val P_KNOWN = P_FLAT + 2
private const val P_SLOT = P_KNOWN + 2
private const val P_RAW = P_SLOT + PALETTE
private const val P_NUMBER = P_RAW + 3 * 256
private const val NUMBER_OLD = P_NUMBER
private const val NUMBER_ROWS = P_NUMBER + 64
private const val NUMBER_FLAT = P_NUMBER + 128
private const val NUMBER_MORE = P_NUMBER + 192
private const val PROBS = P_NUMBER + 4 * 64
private const val TOP = 0x1000000u

internal const val OPAQUE_BLACK = 0xFF000000.toInt()

private class PatchCodec {
    val t1 = IntArray(1 shl T1_BITS)
    val t2 = IntArray(1 shl T2_BITS)
    val palette = IntArray(PALETTE)
    val probs = IntArray(PROBS)

    init {
        reset()
    }

    fun reset() {
        t1.fill(0)
        t2.fill(0)
        palette.fill(0)
        probs.fill(PROB_ONE / 2)
    }
}

private class RangeDecoder(private val codec: PatchCodec, private val src: ByteArray, start: Int, private val end: Int) {
    private var at = start
    private var range = 0xFFFFFFFFu
    private var code = 0u
    private val probs = codec.probs
    private val outs = IntArray(8)

    init {
        repeat(4) { code = (code shl 8) or next() }
    }

    private fun next(): UInt = if (at < end) (src[at++].toInt() and 0xFF).toUInt() else 0u

    private fun normalize() {
        while (range < TOP) {
            range = range shl 8
            code = (code shl 8) or next()
        }
    }

    fun bit(index: Int): Int {
        val prob = probs[index]
        val bound = (range shr PROB_BITS) * prob.toUInt()
        val result: Int
        if (code < bound) {
            range = bound
            probs[index] = prob + ((PROB_ONE - prob) shr PROB_SHIFT)
            result = 1
        } else {
            code -= bound
            range -= bound
            probs[index] = prob - (prob shr PROB_SHIFT)
            result = 0
        }
        normalize()
        return result
    }

    fun plain(bits: Int): UInt {
        var value = 0u
        repeat(bits) {
            range = range shr 1
            var b = 0u
            if (code >= range) {
                code -= range
                b = 1u
            }
            value = (value shl 1) or b
            normalize()
        }
        return value
    }

    fun number(base: Int): Int {
        var bits = 0
        while (bits < 31 && bit(base + bits) == 1) bits++
        var v = 1u
        if (bits >= 1) v = (v shl 1) or bit(base + 32 + bits).toUInt()
        if (bits >= 2) v = (v shl (bits - 1)) or plain(bits - 1)
        val result = v.toLong() - 1
        return if (result > Int.MAX_VALUE) Int.MAX_VALUE else result.toInt()
    }

    fun tree(base: Int, size: Int): Int {
        var node = 1
        while (node < size) node = (node shl 1) or bit(base + node)
        return node and (size - 1)
    }

    fun pixel(w: Int, n: Int, nw: Int, ne: Int, ww: Int, nn: Int, old: Int, same: Int, not: Int): Int {
        val t1 = codec.t1
        val t2 = codec.t2
        val h1 = w * -0x61c8864f + n * -0x7a143589 + nw * -0x3d4d51c3 + ne * 0x27d4eb2f
        var h2 = h1 + ww * 0x165667b1 + nn * -0x2c5d9b93
        h2 = (h2 xor (h2 ushr 15)) * 0x2c1b3c6d
        val i1 = h1 ushr (32 - T1_BITS)
        val i2 = h2 ushr (32 - T2_BITS)
        val tag = (h2 ushr 6) and 63
        val e1 = t1[i1]
        val e2 = t2[i2]
        val c1 = e1 or OPAQUE_BLACK
        val c2 = e2 or OPAQUE_BLACK
        val guess: Int
        val other: Int
        val trust: Int
        if ((e2 ushr 26) == tag && (e2 and 0x03ffffff) != 0) {
            guess = c2
            other = if (c1 != c2) c1 else 0
            trust = 4 + ((e2 ushr 24) and 3)
        } else {
            guess = c1
            other = 0
            trust = e1 ushr 24
        }

        var count = 0
        if (not != 0) outs[count++] = not
        var result = 0
        var found = false
        if (old != 0 && old != not) {
            if (bit(P_OLD + (if (same < 3) same else 3) * 2 + (if (old == guess) 1 else 0)) == 1) {
                result = old
                found = true
            } else {
                outs[count++] = old
            }
        }
        if (!found) {
            var coded = 0
            for (t in 0 until 6) {
                val c = when (t) {
                    0 -> guess
                    1 -> other
                    2 -> w
                    3 -> n
                    4 -> ne
                    else -> nw
                }
                if (c == 0) continue
                var excluded = false
                for (k in 0 until count) if (outs[k] == c) {
                    excluded = true
                    break
                }
                if (excluded) continue
                if (bit(if (t == 0) P_HIT + trust else P_NEAR + coded) == 1) {
                    result = c
                    found = true
                    break
                }
                outs[count++] = c
                if (t != 0) coded++
            }
        }
        if (!found) {
            if (bit(P_KNOWN) == 1) {
                val known = codec.palette[tree(P_SLOT, PALETTE)]
                result = if (known != 0) known else OPAQUE_BLACK
            } else {
                val green = tree(P_RAW, 256)
                result = OPAQUE_BLACK or (((green + expect(w, n, nw, 8)) and 255) shl 8) or
                    ((tree(P_RAW + 256, 256) + expect(w, n, nw, 0) + green) and 255)
                result = result or (((tree(P_RAW + 512, 256) + expect(w, n, nw, 16) + green) and 255) shl 16)
                codec.palette[(result * -0x61c8864f) ushr (32 - PALETTE_BITS)] = result
            }
        }

        val colour = result and 0x00ffffff
        if ((e1 and 0x00ffffff) == colour) {
            if ((e1 ushr 24) < 3) t1[i1] = e1 + 0x1000000
        } else {
            t1[i1] = colour
        }
        if ((e2 ushr 26) == tag && (e2 and 0x00ffffff) == colour) {
            if (((e2 ushr 24) and 3) < 3) t2[i2] = e2 + 0x1000000
        } else {
            t2[i2] = colour or (tag shl 26)
        }
        return result
    }

    private fun expect(w: Int, n: Int, nw: Int, shift: Int): Int {
        val a = (w ushr shift) and 255
        val b = (n ushr shift) and 255
        val c = (nw ushr shift) and 255
        val low = if (a < b) a else b
        val high = if (a < b) b else a
        return if (c <= low) high else if (c >= high) low else a + b - c
    }
}

private fun decodeRect(codec: PatchCodec, bytes: ByteArray, from: Int, to: Int, p: IntArray, history: Int, width: Int, height: Int) {
    val count = width * height
    val flags = bytes[from].toInt() and 0xFF
    if (flags and FLAG_RESET != 0) codec.reset()
    if (flags and FLAG_STORED != 0) {
        if (to - from != 1 + count * 3) throw PatchException("stored patch of the wrong size")
        var b = from + 1
        for (i in 0 until count) {
            p[history + i] = OPAQUE_BLACK or (bytes[b].toInt() and 0xFF) or ((bytes[b + 1].toInt() and 0xFF) shl 8) or ((bytes[b + 2].toInt() and 0xFF) shl 16)
            b += 3
        }
        codec.reset()
        return
    }
    var shift = 0
    var start = from + 1
    if (flags and FLAG_SHIFT != 0) {
        if (to - from < 3) throw PatchException("patch ends early")
        val zigzag = (bytes[start].toInt() and 0xFF) or ((bytes[start + 1].toInt() and 0xFF) shl 8)
        shift = if (zigzag and 1 != 0) -((zigzag + 1) shr 1) else zigzag shr 1
        start += 2
    }
    val d = RangeDecoder(codec, bytes, start, to)

    val hasOld = history > 0
    val base = history
    fun before(y: Int) = (if (y + shift in 0 until height) y + shift else y) * width
    var oldRun = hasOld
    var same = 0
    var x = 0
    var y = 0
    var check = 2166136261u.toInt()
    while (y < height) {
        val row = base + y * width
        var was = if (hasOld) before(y) else 0
        var not = 0
        if (oldRun) {
            var total = d.number(NUMBER_OLD)
            if (total > count - (y * width + x)) throw PatchException("patch run out of range")
            oldRun = false
            same = 0
            while (total > 0) {
                val run = if (total < width - x) total else width - x
                val source = before(y) + x
                p.copyInto(p, base + y * width + x, source, source + run)
                total -= run
                x += run
                if (x == width) {
                    x = 0
                    y++
                }
            }
            if (y >= height) break
            was = before(y)
            not = p[was + x]
        } else if (x == 0 && y > 0) {
            val rows = d.number(NUMBER_ROWS)
            if (rows > height - y) throw PatchException("patch rows out of range")
            if (rows > 0) {
                for (r in 0 until rows) p.copyInto(p, row + r * width, row - width, row)
                y += rows
                same = 0
                continue
            }
        }
        var i = base + y * width + x
        var n = if (y > 0) p[i - width] else if (x > 0) p[i - 1] else OPAQUE_BLACK
        var w = if (x > 0) p[i - 1] else n
        var nw = if (x > 0 && y > 0) p[i - width - 1] else n
        var ne = if (y > 0 && x < width - 1) p[i - width + 1] else n
        if (not == 0 && w == n && n == nw && n == ne) {
            var run = width - x
            if (y > 0) {
                run = 0
                while (x + run < width && p[i - width + run] == w) run++
            }
            if (d.bit(P_FLAT) == 0) {
                if (d.bit(P_FLAT + 1) == 1) run = d.number(NUMBER_FLAT)
                else run += d.number(NUMBER_MORE) + 1
            }
            if (run < 0 || run > width - x) throw PatchException("patch run out of range")
            if (run > 0) {
                p.fill(w, i, i + run)
                same = 0
            }
            x += run
            if (x == width) {
                x = 0
                y++
                continue
            }
            not = w
            i += run
            n = if (y > 0) p[i - width] else if (x > 0) p[i - 1] else OPAQUE_BLACK
            w = if (x > 0) p[i - 1] else n
            nw = if (x > 0 && y > 0) p[i - width - 1] else n
            ne = if (y > 0 && x < width - 1) p[i - width + 1] else n
        }
        val ww = if (x > 1) p[i - 2] else w
        val nn = if (y > 1) p[i - 2 * width] else n
        val old = if (hasOld) p[was + x] else 0
        val pixel = d.pixel(w, n, nw, ne, ww, nn, old, same, not)
        p[i] = pixel
        check = (check xor pixel) * 16777619
        same = if (hasOld && pixel == old) same + 1 else 0
        if (same >= OLD_RUN_AFTER) oldRun = true
        if (++x == width) {
            x = 0
            y++
        }
    }
    if (d.plain(8).toInt() != (check ushr 24)) throw PatchException("patch does not fit what this viewer has")
}

internal fun interface PixelSink {
    fun paint(x: Int, y: Int, width: Int, height: Int, pixels: IntArray, offset: Int)
}

internal class PatchPicture(val width: Int, val height: Int) {
    val pixels = IntArray(width * height)
    private val codec = PatchCodec()
    private var scratch = IntArray(0)

    private inline fun rows(x: Int, y: Int, width: Int, height: Int, each: (at: Int, picture: Int, columns: Int) -> Unit) {
        val columns = minOf(width, this.width - x)
        if (columns <= 0) return
        var row = 0
        while (row < height && y + row < this.height) {
            each(row * width, (y + row) * this.width + x, columns)
            row++
        }
    }

    fun read(x: Int, y: Int, width: Int, height: Int, into: IntArray) =
        rows(x, y, width, height) { at, from, columns -> pixels.copyInto(into, at, from, from + columns) }

    fun write(x: Int, y: Int, width: Int, height: Int, source: IntArray, offset: Int) =
        rows(x, y, width, height) { at, to, columns -> source.copyInto(pixels, to, offset + at, offset + at + columns) }

    fun apply(body: ByteArray, start: Int, sink: PixelSink) {
        class Copy(val x: Int, val y: Int, val width: Int, val height: Int, val pixels: IntArray)
        val copies = ArrayList<Copy>()
        rectangles(body, start) { x, y, width, height, from, to ->
            if (body[from].toInt() and FLAG_COPY == 0) return@rectangles false
            val cursor = Cursor(from + 1)
            val fromX = varint(body, cursor)
            val fromY = varint(body, cursor)
            if (cursor.at > to || fromX + width > this.width || fromY + height > this.height || x + width > this.width || y + height > this.height)
                throw PatchException("patch copy out of range")
            val moved = IntArray(width * height)
            read(fromX, fromY, width, height, moved)
            copies += Copy(x, y, width, height, moved)
            true
        }
        for (copy in copies) {
            write(copy.x, copy.y, copy.width, copy.height, copy.pixels, 0)
            sink.paint(copy.x, copy.y, copy.width, copy.height, copy.pixels, 0)
        }
        rectangles(body, start) { x, y, width, height, from, to ->
            if (body[from].toInt() and FLAG_COPY != 0) return@rectangles true
            val area = width * height
            if (area > this.width * this.height) throw PatchException("patch rectangle larger than the picture")
            val history = if (body[from].toInt() and FLAG_HISTORY != 0) area else 0
            if (scratch.size < history + area) scratch = IntArray(history + area)
            val buffer = scratch
            if (history > 0) {
                buffer.fill(0, 0, history)
                read(x, y, width, height, buffer)
            }
            decodeRect(codec, body, from, to, buffer, history, width, height)
            write(x, y, width, height, buffer, history)
            sink.paint(x, y, width, height, buffer, history)
            true
        }
    }

    companion object {
        fun touches(body: ByteArray, start: Int, rx: Int, ry: Int, rw: Int, rh: Int): Boolean {
            var touches = false
            try {
                rectangles(body, start) { x, y, width, height, _, _ ->
                    touches = x < rx + rw && rx < x + width && y < ry + rh && ry < y + height
                    !touches
                }
            } catch (_: PatchException) {
                return true
            }
            return touches
        }
    }
}

private class Cursor(var at: Int)

private fun varint(body: ByteArray, cursor: Cursor): Int {
    var value = 0
    var shift = 0
    var byte: Int
    do {
        if (cursor.at >= body.size || shift > 28) throw PatchException("patch header cut off")
        byte = body[cursor.at++].toInt() and 0xFF
        value = value or ((byte and 127) shl shift)
        shift += 7
    } while (byte and 128 != 0)
    return value
}

private inline fun rectangles(body: ByteArray, start: Int, each: (x: Int, y: Int, width: Int, height: Int, from: Int, to: Int) -> Boolean) {
    val cursor = Cursor(start)
    val count = varint(body, cursor)
    for (i in 0 until count) {
        val x = varint(body, cursor)
        val y = varint(body, cursor)
        val width = varint(body, cursor)
        val height = varint(body, cursor)
        val size = varint(body, cursor)
        if (size <= 0 || width <= 0 || height <= 0 || size > body.size - cursor.at) throw PatchException("patch rectangle cut off")
        if (!each(x, y, width, height, cursor.at, cursor.at + size)) return
        cursor.at += size
    }
}
