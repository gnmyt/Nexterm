package dev.gnm.nexterm.app

import android.content.ClipData
import android.content.ClipboardManager
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import dev.gnm.nexterm.R
import dev.gnm.nexterm.display.DisplayCanvas
import dev.gnm.nexterm.display.DisplayViewport
import dev.gnm.nexterm.display.Keysym
import dev.gnm.nexterm.display.MouseMode
import dev.gnm.nexterm.session.AppSession
import dev.gnm.nexterm.session.ConnectionState
import kotlin.math.roundToInt

@OptIn(ExperimentalLayoutApi::class)
@Composable
fun DisplaySessionView(session: AppSession, modifier: Modifier = Modifier, onMenu: (() -> Unit)? = null) {
    val display = session.display ?: return
    val viewport = display.viewport
    val context = LocalContext.current
    LaunchedEffect(display) {
        val seen = viewport.state.clipboard.value?.serial ?: 0
        viewport.state.clipboard.collect { clip ->
            if (clip != null && clip.serial > seen) {
                context.getSystemService(ClipboardManager::class.java).setPrimaryClip(ClipData.newPlainText("Remote clipboard", clip.text))
            }
        }
    }
    val hasFrame by viewport.state.hasFrame.watch()
    val error by viewport.state.error.watch()
    val connection by session.connectionState.watch()
    val keyboard = viewport.state.keyboard
    var text by remember { mutableStateOf("") }
    var keysHeight by remember { mutableIntStateOf(0) }
    val focus = remember { FocusRequester() }
    val focusManager = LocalFocusManager.current
    val ime = LocalSoftwareKeyboardController.current
    val imeBottom = WindowInsets.ime.getBottom(LocalDensity.current)
    val keyboardShown = WindowInsets.isImeVisible
    val live = hasFrame && connection != ConnectionState.DISCONNECTED
    val showKeys = live && keyboardShown && !session.isViewOnly
    val toggleKeyboard: () -> Unit = {
        if (keyboardShown) {
            ime?.hide()
            focusManager.clearFocus()
        } else {
            focus.requestFocus()
            ime?.show()
        }
    }
    LaunchedEffect(imeBottom, keysHeight, showKeys) {
        viewport.setObscuredBottom(if (imeBottom > 0) (imeBottom + if (showKeys) keysHeight else 0).toFloat() else 0f)
    }

    Box(modifier.fillMaxSize().background(nxc.terminal)) {
        Column(Modifier.fillMaxSize()) {
            if (connection != ConnectionState.DISCONNECTED) error?.let { ErrorBanner(it, viewport.state::clearError) }
            Box(Modifier.weight(1f).fillMaxWidth()) {
                DisplayCanvas(viewport, Modifier.fillMaxSize())
                if (!session.isViewOnly) BasicTextField(
                    text, { text = it; keyboard.onTextFieldChanged(it) }, Modifier.size(1.dp).alpha(0f).focusRequester(focus),
                    keyboardOptions = KeyboardOptions(autoCorrectEnabled = false, imeAction = ImeAction.Send),
                    keyboardActions = KeyboardActions { keyboard.sendKeyPress(Keysym.ENTER); text = ""; keyboard.resetTextField() },
                )
                ConnectionLoader(!hasFrame && error == null && connection != ConnectionState.DISCONNECTED)
                if (connection == ConnectionState.DISCONNECTED) ConnectionFailed(session.sessionId, error, viewport.state::clearError)
                if (live) FloatingToolbar(viewport, !session.isViewOnly, keyboardShown, onMenu, toggleKeyboard)
            }
        }
        if (showKeys) Box(Modifier.align(Alignment.BottomCenter).windowInsetsPadding(WindowInsets.ime).onSizeChanged { keysHeight = it.height }) {
            ExtraKeys(viewport, toggleKeyboard)
        }
    }
}

@Composable
private fun BoxScope.FloatingToolbar(viewport: DisplayViewport, writable: Boolean, keyboardShown: Boolean, onMenu: (() -> Unit)?, onKeyboard: () -> Unit) {
    var offset by remember { mutableStateOf(IntOffset.Zero) }
    var size by remember { mutableStateOf(IntSize.Zero) }
    var bounds by remember { mutableStateOf(IntSize.Zero) }
    Box(Modifier.matchParentSize().onSizeChanged { bounds = it })
    Box(Modifier.align(Alignment.TopCenter).windowInsetsPadding(WindowInsets.displayCutout).padding(top = 10.dp).offset { offset }) {
        Surface(
            Modifier.onSizeChanged { size = it }.pointerInput(Unit) {
                detectDragGestures { change, drag ->
                    change.consume()
                    val limitX = ((bounds.width - size.width) / 2).coerceAtLeast(0)
                    val limitY = (bounds.height - size.height - 10.dp.roundToPx() * 2).coerceAtLeast(0)
                    offset = IntOffset((offset.x + drag.x.roundToInt()).coerceIn(-limitX, limitX), (offset.y + drag.y.roundToInt()).coerceIn(0, limitY))
                }
            },
            shape = CircleShape, color = ToolbarColor, contentColor = Color.White, border = BorderStroke(1.dp, Color.White.copy(alpha = 0.12f)), shadowElevation = 6.dp,
        ) {
            Row(Modifier.height(48.dp).padding(horizontal = 6.dp), Arrangement.spacedBy(2.dp), Alignment.CenterVertically) {
                if (onMenu != null) {
                    IconButton(onMenu) { Image(painterResource(R.drawable.logo), "Session menu", Modifier.size(22.dp)) }
                    Box(Modifier.width(1.dp).height(22.dp).background(Color.White.copy(alpha = 0.18f)))
                }
                if (writable) {
                    ToolbarButton(Icons.Outlined.Keyboard, if (keyboardShown) "Hide keyboard" else "Show keyboard", keyboardShown, onKeyboard)
                    val touch = viewport.mouseMode == MouseMode.DIRECT
                    ToolbarButton(if (touch) Icons.Outlined.TouchApp else Icons.Outlined.Mouse, if (touch) "Switch to mouse mode" else "Switch to touch mode", false) {
                        viewport.mouseMode = if (touch) MouseMode.VIRTUAL_MOUSE else MouseMode.DIRECT
                    }
                }
                ToolbarButton(Icons.Outlined.FitScreen, "Fit to screen", false, viewport::fit)
            }
        }
    }
}

@Composable
private fun ToolbarButton(icon: ImageVector, description: String, active: Boolean, onClick: () -> Unit) {
    IconButton(onClick, colors = if (active) IconButtonDefaults.iconButtonColors(nxc.accent, nxc.onAccent) else IconButtonDefaults.iconButtonColors()) {
        Icon(icon, description, Modifier.size(22.dp))
    }
}

@Composable
private fun ExtraKeys(viewport: DisplayViewport, onHideKeyboard: () -> Unit) {
    val kb = viewport.state.keyboard
    val ctrl by kb.ctrl.watch()
    val alt by kb.alt.watch()
    val shift by kb.shift.watch()
    KeyBar(true, onHideKeyboard) {
        KeyCap("Ctrl", active = ctrl) { kb.toggleCtrl() }
        KeyCap("Alt", active = alt) { kb.toggleAlt() }
        KeyCap("Shift", active = shift) { kb.toggleShift() }
        Keysym.toolbar.forEach { key -> KeyCap(key.label, repeat = key.keysym in repeatingKeysyms) { kb.sendKeyPress(key.keysym) } }
        KeyCap("Ctrl+Alt+Del") { kb.sendCtrlAltDel() }
    }
}

private val ToolbarColor = Color(0xE61B2027)

private val repeatingKeysyms = setOf(Keysym.UP, Keysym.DOWN, Keysym.LEFT, Keysym.RIGHT, Keysym.BACKSPACE, Keysym.DELETE)
