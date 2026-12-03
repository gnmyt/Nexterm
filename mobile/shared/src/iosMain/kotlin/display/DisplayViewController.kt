package dev.gnm.nexterm.display

import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.ui.Modifier
import androidx.compose.ui.window.ComposeUIViewController
import platform.UIKit.UIViewController

fun DisplayViewController(viewport: DisplayViewport): UIViewController =
    ComposeUIViewController(configure = { enforceStrictPlistSanityCheck = false }) {
        DisplayCanvas(viewport = viewport, modifier = Modifier.fillMaxSize())
    }
