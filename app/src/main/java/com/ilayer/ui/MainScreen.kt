package com.ilayer.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.ilayer.RuntimeInfo
import com.ilayer.RuntimeState
import com.ilayer.ui.theme.MonospaceStyle
import com.ilayer.ui.theme.StatusBusy
import com.ilayer.ui.theme.StatusError
import com.ilayer.ui.theme.StatusIdle
import com.ilayer.ui.theme.StatusReady

@Composable
fun MainScreen(
    info: RuntimeInfo,
    onInitialize: () -> Unit,
    onShutdown: () -> Unit,
    onOpenAnalyze: () -> Unit,
    onOpenLoader: () -> Unit,
    onOpenConsole: () -> Unit,
    onOpenAbout: () -> Unit,
) {
    val context = LocalContext.current
    val appVersion = remember(context) {
        runCatching {
            context.packageManager.getPackageInfo(context.packageName, 0).versionName
        }.getOrNull() ?: "unknown"
    }

    Scaffold { padding ->
        Box(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding),
            contentAlignment = Alignment.TopCenter,
        ) {
            Column(
                modifier = Modifier
                    .widthIn(max = 640.dp)
                    .fillMaxWidth()
                    .verticalScroll(rememberScrollState())
                    .padding(horizontal = 20.dp, vertical = 24.dp),
                verticalArrangement = Arrangement.spacedBy(16.dp),
            ) {
                Header(appVersion)
                StatusCard(info)
                RuntimeControls(info, onInitialize, onShutdown)
                NavigationCard(
                    title = "Analyze IPA / IPSW",
                    subtitle = "Choose a firmware or app file and see what is inside",
                    onClick = onOpenAnalyze,
                )
                NavigationCard(
                    title = "Mach-O loader test",
                    subtitle = "Load and run built-in arm64 test programs",
                    onClick = onOpenLoader,
                )
                NavigationCard(
                    title = "Runtime Console",
                    subtitle = "Native diagnostic log",
                    onClick = onOpenConsole,
                )
                NavigationCard(
                    title = "About",
                    subtitle = "Project and development stage",
                    onClick = onOpenAbout,
                )
            }
        }
    }
}

@Composable
private fun Header(appVersion: String) {
    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
        Text(
            text = "iLayer",
            style = MaterialTheme.typography.displayMedium,
            fontWeight = FontWeight.SemiBold,
            color = MaterialTheme.colorScheme.primary,
        )
        Text(
            text = "iOS compatibility layer for Android",
            style = MaterialTheme.typography.titleMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Surface(
            shape = RoundedCornerShape(50),
            color = MaterialTheme.colorScheme.secondaryContainer,
            modifier = Modifier.padding(top = 8.dp),
        ) {
            Text(
                text = "Version $appVersion · Stage 5",
                style = MaterialTheme.typography.labelLarge,
                modifier = Modifier.padding(horizontal = 12.dp, vertical = 6.dp),
            )
        }
    }
}

@Composable
private fun StatusCard(info: RuntimeInfo) {
    Card(
        shape = RoundedCornerShape(28.dp),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
        ),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier.padding(20.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Box(
                    modifier = Modifier
                        .size(12.dp)
                        .background(statusColor(info), CircleShape),
                )
                Spacer(Modifier.size(10.dp))
                Text(
                    text = "Runtime status",
                    style = MaterialTheme.typography.titleMedium,
                )
            }
            Text(
                text = if (info.busy) "Working…" else info.statusText,
                style = MaterialTheme.typography.headlineSmall,
                fontWeight = FontWeight.Medium,
            )
            HorizontalDivider()
            InfoRow("Architecture", info.architecture.ifEmpty { "—" })
            InfoRow("Runtime version", info.runtimeVersion.ifEmpty { "—" })
            info.bridgeError?.let {
                Text(
                    text = it,
                    style = MonospaceStyle,
                    color = MaterialTheme.colorScheme.error,
                )
            }
        }
    }
}

@Composable
private fun InfoRow(label: String, value: String) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.SpaceBetween,
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Text(
            text = value,
            style = MonospaceStyle,
        )
    }
}

@Composable
private fun RuntimeControls(
    info: RuntimeInfo,
    onInitialize: () -> Unit,
    onShutdown: () -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Button(
            onClick = onInitialize,
            enabled = info.canInitialize,
            modifier = Modifier
                .weight(1f)
                .height(52.dp),
        ) {
            Text("Initialize")
        }
        FilledTonalButton(
            onClick = onShutdown,
            enabled = info.canShutdown,
            modifier = Modifier
                .weight(1f)
                .height(52.dp),
        ) {
            Text("Shutdown")
        }
    }
}

@Composable
private fun NavigationCard(title: String, subtitle: String, onClick: () -> Unit) {
    Card(
        onClick = onClick,
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.surfaceContainer,
        ),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(modifier = Modifier.padding(horizontal = 20.dp, vertical = 16.dp)) {
            Text(text = title, style = MaterialTheme.typography.titleMedium)
            Text(
                text = subtitle,
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

private fun statusColor(info: RuntimeInfo): Color = when {
    info.busy -> StatusBusy
    else -> when (info.state) {
        RuntimeState.READY -> StatusReady
        RuntimeState.INITIALIZING, RuntimeState.SHUTTING_DOWN -> StatusBusy
        RuntimeState.FAILED, RuntimeState.UNAVAILABLE -> StatusError
        RuntimeState.NOT_INITIALIZED -> StatusIdle
    }
}
