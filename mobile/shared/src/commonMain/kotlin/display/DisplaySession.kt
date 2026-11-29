package dev.gnm.nexterm.display

import dev.gnm.nexterm.session.BrowserControl
import dev.gnm.nexterm.session.ConnectionState
import io.ktor.client.HttpClient
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.flow.StateFlow

class DisplaySession internal constructor(
    http: HttpClient,
    url: () -> String,
    userAgent: String,
    scope: CoroutineScope,
    val viewOnly: Boolean,
    browser: BrowserControl?,
    onEnded: () -> Unit,
    onLost: (Boolean) -> Unit,
) {
    val state = DisplayState(viewOnly)
    private val client = StreamClient(http, url, userAgent, scope, state, browser, onEnded, onLost).also { state.client = it }
    val viewport = DisplayViewport(state)

    val connectionState: StateFlow<ConnectionState> get() = client.state

    internal fun setForeground(foreground: Boolean) = client.setForeground(foreground)

    internal fun reconnect() = client.reconnect()

    internal fun close() {
        viewport.dispose()
        client.close()
    }
}
