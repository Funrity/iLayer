package com.ilayer.ui

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material3.AlertDialog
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
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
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
import com.ilayer.ImportStat
import com.ilayer.MachODetail
import com.ilayer.RunUiState
import com.ilayer.RuntimeBridge
import com.ilayer.Severity
import com.ilayer.ui.theme.MonospaceStyle
import com.ilayer.ui.theme.StatusBusy
import com.ilayer.ui.theme.StatusError
import com.ilayer.ui.theme.StatusIdle

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun AnalyzeScreen(viewModel: AnalysisViewModel, onBack: () -> Unit) {
    val state by viewModel.state.collectAsState()
    val runState by viewModel.run.collectAsState()
    val uiActive by viewModel.uiActive.collectAsState()
    val context = LocalContext.current
    val metrics = context.resources.displayMetrics

    when (val r = runState) {
        RunUiState.Idle -> {}
        is RunUiState.Running -> if (uiActive) {
            AppScreen(onStop = { RuntimeBridge.uiQuit() })
        } else AlertDialog(
            onDismissRequest = {},
            confirmButton = {},
            title = { Text("Running ${r.title}") },
            text = { Text("Loading and running main() (30 s limit)...") },
        )
        is RunUiState.Done -> AlertDialog(
            onDismissRequest = viewModel::dismissRun,
            confirmButton = { TextButton(onClick = viewModel::dismissRun) { Text("Close") } },
            dismissButton = { TextButton(onClick = { copyToClipboard(context, r.text) }) { Text("Copy") } },
            title = { Text(if (r.ok) "Finished: ${r.title}" else "Stopped: ${r.title}") },
            text = {
                Text(
                    r.text,
                    style = MonospaceStyle,
                    modifier = Modifier.heightIn(max = 420.dp).verticalScroll(rememberScrollState()),
                )
            },
        )
    }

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
                        onRun = { c -> viewModel.runCandidate(c, metrics.widthPixels, metrics.heightPixels) },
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
                "Stages 1-2 only analyze: nothing is launched yet. Large firmware files can take a few minutes.",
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
    onRun: (Candidate) -> Unit,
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
                    "These are the programs found, best first. \"Try to run\" loads the program and runs main(); " +
                        "most apps stop at the first missing UIKit function, and the result names it.",
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            items(report.candidates) { CandidateCard(it, onRun = { c -> onRun(c) }) }
        }

        if (report.importStats.isNotEmpty()) {
            item {
                SectionTitle("Most needed by these apps")
                Text(
                    "Functions and Objective-C classes imported by the most programs: this is what the loader " +
                        "and the runtime have to provide first.",
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            item { ImportStatsCard(report.importStats, report.candidates.size) }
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
private fun CandidateCard(c: Candidate, onRun: (Candidate) -> Unit) {
    var expanded by remember { mutableStateOf(false) }
    Card(
        shape = RoundedCornerShape(20.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
        modifier = Modifier.fillMaxWidth().clickable(enabled = c.detail != null) { expanded = !expanded },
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
            Button(onClick = { onRun(c) }, modifier = Modifier.fillMaxWidth()) { Text("Try to run") }
            val detail = c.detail
            if (detail != null) {
                Text(
                    if (expanded) "Hide Mach-O details" else "Tap for Mach-O details",
                    style = MaterialTheme.typography.labelMedium,
                    color = MaterialTheme.colorScheme.primary,
                )
                if (expanded) DetailView(detail)
            }
        }
    }
}

@Composable
private fun DetailLabel(text: String) {
    Text(text, style = MaterialTheme.typography.labelLarge, color = MaterialTheme.colorScheme.primary, modifier = Modifier.padding(top = 8.dp))
}

@Composable
private fun DetailLine(text: String) {
    Text(text, style = MonospaceStyle, color = MaterialTheme.colorScheme.onSurfaceVariant)
}

private fun hex(v: Long): String = "0x" + java.lang.Long.toHexString(v)

private fun humanBytes(v: Long): String = when {
    v >= 1L shl 20 -> String.format(java.util.Locale.US, "%.1f MiB", v / 1048576.0)
    v >= 1L shl 10 -> String.format(java.util.Locale.US, "%.1f KiB", v / 1024.0)
    else -> "$v B"
}

@Composable
private fun DetailView(d: MachODetail) {
    Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
        if (!d.valid) {
            Text(d.error.ifEmpty { "The binary could not be analyzed." }, style = MaterialTheme.typography.bodySmall, color = StatusError)
            return@Column
        }
        DetailLabel("Image")
        DetailLine("${d.arch} ${d.fileType}" + if (d.flags.isNotEmpty()) " [${d.flags.joinToString(" ")}]" else "")
        if (d.platform.isNotEmpty()) DetailLine("${d.platform}, min ${d.minOs}, SDK ${d.sdk}")
        if (d.uuid.isNotEmpty()) DetailLine("UUID ${d.uuid}")
        if (d.sourceVersion.isNotEmpty()) DetailLine("source version ${d.sourceVersion}")
        if (d.hasEntry) DetailLine("entry point offset ${hex(d.entryOffset)}")
        DetailLine("code ${humanBytes(d.textSize)}, ${d.loadCommandCount} load commands")
        DetailLine(
            (if (d.hasCodeSignature) "signed" else "unsigned") +
                ", " + (if (d.chainedFixups) "chained fixups" else if (d.dyldInfo) "classic dyld info" else "no dyld info") +
                if (d.encrypted) ", ENCRYPTED" else "",
        )

        DetailLabel("Segments")
        d.segments.forEach { g ->
            DetailLine("${g.name.padEnd(12)} ${g.prot} ${hex(g.vmAddr)} +${humanBytes(g.vmSize)}")
            if (g.sections.isNotEmpty()) {
                DetailLine("   " + g.sections.joinToString(", ") { it.name })
            }
        }

        DetailLabel("Linked libraries (${d.dylibs.size})")
        d.dylibs.forEach { DetailLine((if (it.kind == "load") "" else "[${it.kind}] ") + it.name) }
        d.rpaths.forEach { DetailLine("rpath $it") }

        DetailLabel("Imports")
        if (!d.symbolsRead) {
            DetailLine("no symbol table was read")
        } else {
            DetailLine("${d.undefinedCount} imported of ${d.symbolCount} symbols")
            d.imports.forEach { g ->
                DetailLine("${g.count} from ${g.library.substringAfterLast('/')}")
                if (g.sample.isNotEmpty()) DetailLine("   " + g.sample.take(12).joinToString(" "))
            }
        }
        if (d.importedClassCount > 0) {
            DetailLabel("Objective-C classes used (${d.importedClassCount})")
            DetailLine(d.importedClasses.joinToString(" ") + if (d.importedClassCount > d.importedClasses.size) " ..." else "")
        }
        if (d.hasObjc || d.hasSwift) {
            DetailLabel("Language runtime")
            DetailLine(
                (if (d.hasObjc) "Objective-C: ${d.objcClassCount} classes, ${d.objcCategoryCount} categories, " +
                    "${d.objcProtocolCount} protocols, ${d.objcSelectorCount} selector names" else "") +
                    if (d.hasSwift) (if (d.hasObjc) "\n" else "") + "Swift: ${d.swiftTypeCount} types, ${d.swiftProtocolCount} protocols" else "",
            )
            if (d.objcClassNames.isNotEmpty()) DetailLine("classes: " + d.objcClassNames.take(20).joinToString(" "))
        }
        d.notes.forEach { Text(it, style = MaterialTheme.typography.bodySmall, color = StatusBusy) }
    }
}

@Composable
private fun ImportStatsCard(stats: List<ImportStat>, programs: Int) {
    Card(
        shape = RoundedCornerShape(20.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(modifier = Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(2.dp)) {
            DetailLabel("Functions (used by N of $programs programs)")
            stats.filter { it.kind == "function" }.take(40).forEach { DetailLine("${it.apps.toString().padStart(4)}  ${it.name}") }
            DetailLabel("Objective-C classes")
            stats.filter { it.kind == "class" }.take(40).forEach { DetailLine("${it.apps.toString().padStart(4)}  ${it.name}") }
        }
    }
}

private fun copyToClipboard(context: Context, text: String) {
    val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
    cm.setPrimaryClip(ClipData.newPlainText("iLayer analysis report", text))
}
