package dev.gnm.nexterm.display

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

data class DisplayKey(val label: String, val keysym: Int)

object Keysym {
    const val ESCAPE = 0xFF1B
    const val TAB = 0xFF09
    const val ENTER = 0xFF0D
    const val BACKSPACE = 0xFF08
    const val DELETE = 0xFFFF
    const val UP = 0xFF52
    const val DOWN = 0xFF54
    const val LEFT = 0xFF51
    const val RIGHT = 0xFF53
    const val HOME = 0xFF50
    const val END = 0xFF57
    const val PAGE_UP = 0xFF55
    const val PAGE_DOWN = 0xFF56
    const val CTRL = 0xFFE3
    const val ALT = 0xFFE9
    const val SHIFT = 0xFFE1

    val toolbar: List<DisplayKey> = listOf(
        "Esc" to ESCAPE, "Tab" to TAB, "Enter" to ENTER, "Backspace" to BACKSPACE, "Delete" to DELETE,
        "↑" to UP, "↓" to DOWN, "←" to LEFT, "→" to RIGHT, "Home" to HOME, "End" to END, "Page Up" to PAGE_UP, "Page Down" to PAGE_DOWN,
    ).map { DisplayKey(it.first, it.second) }

    fun fromCodePoint(codePoint: Int): Int = when (codePoint) {
        '\n'.code, '\r'.code -> ENTER
        '\t'.code -> TAB
        '\b'.code -> BACKSPACE
        0x1B -> ESCAPE
        else -> if (codePoint < 128) codePoint else codePoint + 0x01000000
    }

    fun forText(text: String): List<Int> {
        val result = ArrayList<Int>(text.length)
        var i = 0
        while (i < text.length) {
            val c = text[i]
            if (c.isHighSurrogate() && i + 1 < text.length && text[i + 1].isLowSurrogate()) {
                result.add(fromCodePoint(0x10000 + ((c.code - 0xD800) shl 10) + (text[i + 1].code - 0xDC00)))
                i += 2
            } else {
                result.add(fromCodePoint(c.code))
                i++
            }
        }
        return result
    }
}

class DisplayKeyboard internal constructor(private val client: StreamClient) {
    private val _ctrl = MutableStateFlow(false)
    private val _alt = MutableStateFlow(false)
    private val _shift = MutableStateFlow(false)
    val ctrl: StateFlow<Boolean> = _ctrl.asStateFlow()
    val alt: StateFlow<Boolean> = _alt.asStateFlow()
    val shift: StateFlow<Boolean> = _shift.asStateFlow()

    private var previousText = ""

    fun sendKeyPress(keysym: Int) {
        client.sendKey(true, keysym)
        client.later(KEY_HOLD_MILLIS) { client.sendKey(false, keysym) }
    }

    fun toggleCtrl() = toggle(_ctrl, Keysym.CTRL)
    fun toggleAlt() = toggle(_alt, Keysym.ALT)
    fun toggleShift() = toggle(_shift, Keysym.SHIFT)

    private fun toggle(flag: MutableStateFlow<Boolean>, keysym: Int) {
        flag.value = !flag.value
        client.sendKey(flag.value, keysym)
    }

    fun releaseModifiers() {
        listOf(_ctrl to Keysym.CTRL, _alt to Keysym.ALT, _shift to Keysym.SHIFT).forEach { (flag, keysym) ->
            if (flag.value) {
                flag.value = false
                client.sendKey(false, keysym)
            }
        }
    }

    fun sendText(text: String) {
        Keysym.forText(text).forEach(::sendKeyPress)
        releaseModifiers()
    }

    fun sendCtrlAltDel() {
        client.sendKey(true, Keysym.CTRL)
        client.sendKey(true, Keysym.ALT)
        sendKeyPress(Keysym.DELETE)
        client.later(100) {
            client.sendKey(false, Keysym.ALT)
            client.sendKey(false, Keysym.CTRL)
        }
    }

    fun onTextFieldChanged(text: String) {
        val previous = previousText
        previousText = text
        when {
            text.length < previous.length -> repeat(previous.length - text.length) { sendKeyPress(Keysym.BACKSPACE) }
            text.length > previous.length -> sendText(text.substring(previous.length))
        }
    }

    fun resetTextField() {
        previousText = ""
    }

    private companion object {
        const val KEY_HOLD_MILLIS = 50L
    }
}
