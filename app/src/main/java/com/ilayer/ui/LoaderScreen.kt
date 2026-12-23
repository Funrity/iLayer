package com.ilayer.ui

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.ilayer.LoaderUiState
import com.ilayer.LoaderViewModel
import com.ilayer.RuntimeBridge
import com.ilayer.ui.theme.MonospaceStyle
import com.ilayer.ui.theme.StatusBusy
import com.ilayer.ui.theme.StatusError
import com.ilayer.ui.theme.StatusReady

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun LoaderScreen(viewModel: LoaderViewModel, onBack: () -> Unit) {
    val state by viewModel.state.collectAsState()
    val uiActive by viewModel.uiActive.collectAsState()
    val demoResult by viewModel.demoResult.collectAsState()
    val metrics = LocalContext.current.resources.displayMetrics
    if (uiActive) AppScreen(onStop = { RuntimeBridge.uiQuit() })
    Scaffold(
        topBar = {
            TopAppBar(
                title = { Text("Mach-O loader test") },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(Icons.AutoMirrored.Filled.ArrowBack, contentDescription = "Back")
                    }
                },
            )
        },
    ) { padding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding)
                .verticalScroll(rememberScrollState())
                .padding(horizontal = 16.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Card(
                shape = RoundedCornerShape(24.dp),
                colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerHigh),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(modifier = Modifier.padding(20.dp), verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    Text("Stage 3–5 self-test", style = MaterialTheme.typography.titleLarge)
                    Text(
                        "Loads three small arm64 iOS programs built into the app: it maps them into memory, applies " +
                            "rebases and binds (classic and chained fixups), binds imports to a tiny libSystem " +
                            "replacement and runs them. The third one calls a function that does not exist and " +
                            "must crash with a clear message.",
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Button(
                        onClick = viewModel::run,
                        enabled = state !is LoaderUiState.Running,
                        modifier = Modifier.fillMaxWidth().height(52.dp),
                    ) {
                        Text(if (state is LoaderUiState.Running) "Running…" else "Run self-test")
                    }
                }
            }
            Card(
                shape = RoundedCornerShape(24.dp),
                colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerHigh),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(modifier = Modifier.padding(20.dp), verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    Text("Stage 6 demo app", style = MaterialTheme.typography.titleLarge)
                    Text(
                        "Runs a small built-in UIKit app (a label, a button and a custom view) on the native UIKit " +
                            "subset and shows its screen. Tap the button; use Stop to leave.",
                        style = MaterialTheme.typography.bodyMedium,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Button(
                        onClick = { viewModel.runDemo(metrics.widthPixels, metrics.heightPixels) },
                        modifier = Modifier.fillMaxWidth().height(52.dp),
                    ) { Text("Run demo app") }
                    if (demoResult.isNotEmpty()) Text(demoResult, style = MonospaceStyle)
                }
            }
            when (val s = state) {
                LoaderUiState.Idle, LoaderUiState.Running -> Unit
                is LoaderUiState.Failed -> Text(s.message, color = StatusError)
                is LoaderUiState.Done -> {
                    Text(
                        if (s.allPassed) "All checks passed" else "Some checks failed",
                        style = MaterialTheme.typography.titleMedium,
                        color = if (s.allPassed) StatusReady else StatusError,
                    )
                    if (!s.executed) {
                        Text("Programs were loaded but not executed on this device.", color = StatusBusy)
                    }
                    Text(s.text, style = MonospaceStyle)
                }
            }
        }
    }
}
