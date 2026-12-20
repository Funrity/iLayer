package com.ilayer.ui

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SuggestionChip
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.ilayer.AnalysisReport
import com.ilayer.AnalysisUiState
import com.ilayer.AnalysisViewModel
import com.ilayer.Candidate
import com.ilayer.Finding
import com.ilayer.Severity
import com.ilayer.ui.theme.MonospaceStyle
import com.ilayer.ui.theme.StatusBusy
import com.ilayer.ui.theme.StatusError
import com.ilayer.ui.theme.StatusIdle

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun AnalyzeScreen(viewModel: AnalysisViewModel, onBack: () -> Unit) {
    val state by viewModel.state.collectAsState()
    val context = LocalContext.current

    // IPA and IPSW have no registered MIME type, so allow any file.
    val picker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) viewModel.start(uri)
    }

    // A long IPSW analysis must not be interrupted by the screen turning off.
    val view = LocalView.current
    val running = state is AnalysisUiState.Running
    DisposableEffect(running) {
        view.keepScreenOn = running
        onDispose { view.keepScreenOn = false }
    }

    Scaffold(
        topBar = {
            TopAppBar(
                title = { Text("Analyze IPA / IPSW") },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(Icons.AutoMirrored.Filled.ArrowBack, contentDescription = "Back")
                    }
                },
            )
        },
    ) { padding ->
        Box(
            modifier = Modifier
                .fillMaxSize()
                .padding(padding),
            contentAlignment = Alignment.TopCenter,
        ) {
            Column(
                modifier = Modifier
                    .widthIn(max = 720.dp)
                    .fillMaxSize()
                    .padding(horizontal = 16.dp, vertical = 8.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                when (val s = state) {
                    AnalysisUiState.Idle -> PickerCard { picker.launch(arrayOf("*/*")) }
                    is AnalysisUiState.Running -> RunningCard(s, onCancel = viewModel::cancel)
                    is AnalysisUiState.Failed -> {
                        MessageCard(title = "Analysis failed", body = s.message, error = true)
                        Button(onClick = { picker.launch(arrayOf("*/*")) }, modifier = Modifier.fillMaxWidth()) {
                            Text("Choose another file")
                        }
                    }
                    is AnalysisUiState.Done -> ReportView(
                        fileName = s.fileName,
                        report = s.report,
                        onPickAnother = { picker.launch(arrayOf("*/*")) },
                        onCopy = { copyToClipboard(context, s.report.rawJson) },
                    )
                }
            }
        }
    }
}

@Composable
private fun PickerCard(onPick: () -> Unit) {
    Card(
        shape = RoundedCornerShape(28.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerHigh),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(modifier = Modifier.padding(20.dp), verticalArrangement = Arrangement.spacedBy(12.dp)) {
            Text("Choose a firmware or an app", style = MaterialTheme.typography.titleLarge)
            Text(
                "Pick an .ipsw (iOS firmware) or an .ipa (app). iLayer reads the file in place, " +
                    "works out what is inside and lists the programs it could run in future stages.",
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Text(
                "Stage 1 analyzes only: nothing is launched yet. Large firmware files can take a few minutes.",
                style = MaterialTheme.typography.bodyMedium,
            )
            Button(onClick = onPick, modifier = Modifier.fillMaxWidth().height(52.dp)) {
                Text("Choose file")
            }
        }
    }
}

@Composable
private fun RunningCard(state: AnalysisUiState.Running, onCancel: () -> Unit) {
    Card(
        shape = RoundedCornerShape(28.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerHigh),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(modifier = Modifier.padding(20.dp), verticalArrangement = Arrangement.spacedBy(12.dp)) {
            Text(state.fileName, style = MaterialTheme.typography.titleMedium)
            LinearProgressIndicator(progress = { state.fraction }, modifier = Modifier.fillMaxWidth())
            Text(state.stage, style = MonospaceStyle)
            OutlinedButton(onClick = onCancel, enabled = !state.cancelling) {
                Text(if (state.cancelling) "Cancelling…" else "Cancel")
            }
        }
    }
}

@Composable
private fun MessageCard(title: String, body: String, error: Boolean = false) {
    Card(
        shape = RoundedCornerShape(24.dp),
        colors = CardDefaults.cardColors(
            containerColor = if (error) MaterialTheme.colorScheme.errorContainer else MaterialTheme.colorScheme.surfaceContainerHigh,
        ),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(modifier = Modifier.padding(20.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Text(title, style = MaterialTheme.typography.titleMedium)
            Text(body, style = MaterialTheme.typography.bodyMedium)
        }
    }
}

@Composable
private fun ReportView(
    fileName: String,
    report: AnalysisReport,
    onPickAnother: () -> Unit,
    onCopy: () -> Unit,
) {
    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        item {
            Card(
                shape = RoundedCornerShape(28.dp),
                colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainerHigh),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(modifier = Modifier.padding(20.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    Text(
                        when (report.kind) {
                            "ipa" -> "APP (IPA)"
                            "ipsw" -> "FIRMWARE (IPSW)"
                            else -> "UNRECOGNIZED FILE"
                        },
                        style = MaterialTheme.typography.labelLarge,
                        color = MaterialTheme.colorScheme.primary,
                    )
                    Text(report.title.ifEmpty { fileName }, style = MaterialTheme.typography.headlineSmall)
                    if (report.subtitle.isNotEmpty()) {
                        Text(report.subtitle, style = MonospaceStyle, color = MaterialTheme.colorScheme.onSurfaceVariant)
                    }
                    if (report.cancelled) {
                        Text("The analysis was cancelled; the results below are partial.", color = StatusBusy)
                    }
                }
            }
        }

        if (report.findings.isNotEmpty()) {
            item { SectionTitle("Findings") }
            items(report.findings) { FindingCard(it) }
        }

        if (report.candidates.isNotEmpty()) {
            item {
                SectionTitle("What could be launched")
                Text(
                    "Nothing can be launched yet. These are the programs found, best first, with the " +
                        "roadmap stage each one needs.",
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            items(report.candidates) { CandidateCard(it) }
        }

        if (report.facts.isNotEmpty()) {
            item { SectionTitle("Details") }
            item {
                Card(
                    shape = RoundedCornerShape(20.dp),
                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(modifier = Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        report.facts.forEach { fact ->
                            Column {
                                Text(fact.label, style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.onSurfaceVariant)
                                Text(fact.value, style = MonospaceStyle)
                            }
                        }
                    }
                }
            }
        }

        item {
            Row(modifier = Modifier.fillMaxWidth().padding(bottom = 16.dp), horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                Button(onClick = onPickAnother, modifier = Modifier.weight(1f)) { Text("Another file") }
                FilledTonalButton(onClick = onCopy, modifier = Modifier.weight(1f)) { Text("Copy report") }
            }
        }
    }
}

@Composable
private fun SectionTitle(text: String) {
    Text(text, style = MaterialTheme.typography.titleMedium, fontWeight = FontWeight.SemiBold, modifier = Modifier.padding(top = 8.dp))
}

@Composable
private fun FindingCard(finding: Finding) {
    val (label, color) = when (finding.severity) {
        Severity.BLOCKER -> "Problem" to StatusError
        Severity.WARNING -> "Note" to StatusBusy
        Severity.INFO -> "Info" to StatusIdle
    }
    Card(
        shape = RoundedCornerShape(20.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(modifier = Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
            Text(label.uppercase(), style = MaterialTheme.typography.labelSmall, color = color, fontWeight = FontWeight.Bold)
            Text(finding.text, style = MaterialTheme.typography.bodyMedium)
        }
    }
}

@OptIn(androidx.compose.foundation.layout.ExperimentalLayoutApi::class)
@Composable
private fun CandidateCard(c: Candidate) {
    Card(
        shape = RoundedCornerShape(20.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(modifier = Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Text(c.title, style = MaterialTheme.typography.titleMedium)
            if (c.subtitle.isNotEmpty()) {
                Text(c.subtitle, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
            Text(c.path, style = MonospaceStyle, color = MaterialTheme.colorScheme.onSurfaceVariant)
            FlowRow(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                SuggestionChip(onClick = {}, label = { Text(c.kind) })
                if (c.arch.isNotEmpty()) SuggestionChip(onClick = {}, label = { Text(c.arch) })
                if (c.usable && c.requiresStage > 0) {
                    SuggestionChip(onClick = {}, label = { Text(if (c.requiresStage >= 8) "beyond roadmap" else "needs Stage ${c.requiresStage}") })
                }
                if (c.dylibCount > 0) SuggestionChip(onClick = {}, label = { Text("${c.dylibCount} libs") })
            }
            if (c.usable && c.requirement.isNotEmpty()) {
                Text(c.requirement, style = MaterialTheme.typography.bodySmall)
            }
            c.blockers.forEach { Text(it, style = MaterialTheme.typography.bodySmall, color = StatusError) }
            c.notes.forEach { Text(it, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant) }
        }
    }
}

private fun copyToClipboard(context: Context, text: String) {
    val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
    cm.setPrimaryClip(ClipData.newPlainText("iLayer analysis report", text))
}
