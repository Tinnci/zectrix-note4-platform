package dev.note4.companion

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.ElevatedCard
import androidx.compose.material3.ExperimentalMaterial3ExpressiveApi
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.LoadingIndicator
import androidx.compose.material3.MaterialExpressiveTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.Typography
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp

@OptIn(ExperimentalMaterial3ExpressiveApi::class)
@Composable
fun Note4CompanionScreen(
    snapshot: GattSnapshot,
    associationCount: Int,
    associationPending: Boolean,
    approvedDevices: List<String>,
    hasPendingTapWithoutApproval: Boolean,
    actionNotice: String?,
    readingProgress: ReaderProgress?,
    readerNotice: String?,
    transfers: CompanionTransferModel,
    hasOfflineQueue: Boolean,
    pendingUpdates: Int,
    onSelectDevice: (String) -> Unit,
    onCancelConnection: () -> Unit,
    onBeginAssociation: () -> Unit,
    onReconnect: () -> Unit,
    onConnect: () -> Unit,
    onResumeReadingProgress: (ReaderProgress) -> Unit,
) {
    MaterialExpressiveTheme(typography = Typography()) {
        Surface(modifier = Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.surface) {
            Column(
                modifier = Modifier.fillMaxSize()
                    .windowInsetsPadding(WindowInsets.safeDrawing)
                    .verticalScroll(rememberScrollState())
                    .padding(horizontal = 24.dp, vertical = 28.dp),
                horizontalAlignment = Alignment.CenterHorizontally,
            ) {
                Text(
                    "Note4",
                    modifier = Modifier.fillMaxWidth(),
                    style = MaterialTheme.typography.titleLarge,
                    fontWeight = FontWeight.SemiBold,
                )
                Spacer(Modifier.height(24.dp))
                ConnectionHero(snapshot, associationCount)
                Spacer(Modifier.height(32.dp))
                PrimaryAction(
                    snapshot = snapshot,
                    associationCount = associationCount,
                    associationPending = associationPending,
                    hasPendingTapWithoutApproval = hasPendingTapWithoutApproval,
                    onCancelConnection = onCancelConnection,
                    onBeginAssociation = onBeginAssociation,
                    onReconnect = onReconnect,
                    onConnect = onConnect,
                )
                actionNotice?.let {
                    Spacer(Modifier.height(12.dp))
                    Text(it, style = MaterialTheme.typography.bodyMedium)
                }
                if (approvedDevices.size > 1) approvedDevices.forEach { address ->
                    TextButton(onClick = { onSelectDevice(address) }) { Text(address) }
                }
                readingProgress?.let { progress ->
                    Spacer(Modifier.height(24.dp))
                    ReadingProgressCard(
                        progress = progress,
                        hasOfflineQueue = hasOfflineQueue,
                        readerNotice = readerNotice,
                        onResume = { onResumeReadingProgress(progress) },
                    )
                }
                Spacer(Modifier.height(24.dp))
                CompanionExtras(transfers, hasOfflineQueue, pendingUpdates)
                Spacer(Modifier.height(24.dp))
                Diagnostics(snapshot, associationCount)
            }
        }
    }
}

@OptIn(ExperimentalMaterial3ExpressiveApi::class)
@Composable
private fun ConnectionHero(value: GattSnapshot, associationCount: Int) {
    val active = value.state in setOf(
        GattState.CONNECTING, GattState.DISCOVERING, GattState.SUBSCRIBING,
        GattState.PAIRING, GattState.VERIFYING_LINK, GattState.NEGOTIATING_PROTOCOL,
        GattState.SYNCHRONIZING,
    )
    Surface(
        modifier = Modifier.size(104.dp),
        shape = CircleShape,
        color = when (value.state) {
            GattState.READY -> MaterialTheme.colorScheme.primaryContainer
            GattState.FAULT -> MaterialTheme.colorScheme.errorContainer
            else -> MaterialTheme.colorScheme.secondaryContainer
        },
    ) {
        Row(horizontalArrangement = Arrangement.Center, verticalAlignment = Alignment.CenterVertically) {
            if (active) LoadingIndicator(modifier = Modifier.size(54.dp))
            else Text(
                when (value.state) {
                    GattState.READY -> "Ready"
                    GattState.FAULT -> "Error"
                    else -> "Note4"
                },
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.Bold,
            )
        }
    }
    Spacer(Modifier.height(24.dp))
    Text(
        when (value.state) {
            GattState.CONNECTING -> "Connecting…"
            GattState.DISCOVERING, GattState.SUBSCRIBING -> "Setting up the connection…"
            GattState.PAIRING -> "Secure pairing required"
            GattState.VERIFYING_LINK -> "Verifying secure link…"
            GattState.NEGOTIATING_PROTOCOL -> "Starting the Note4 session…"
            GattState.SYNCHRONIZING -> "Restoring saved updates…"
            GattState.READY -> "Connected securely"
            GattState.FAULT -> "Connection needs attention"
            GattState.DISCONNECTED -> "Note4 is disconnected"
            else -> if (associationCount == 0) "Pair your Note4" else "Ready to connect"
        },
        style = MaterialTheme.typography.headlineSmall,
        fontWeight = FontWeight.Bold,
        textAlign = TextAlign.Center,
    )
    Spacer(Modifier.height(8.dp))
    Text(
        value.detail,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
        style = MaterialTheme.typography.bodyLarge,
        textAlign = TextAlign.Center,
    )
}

@Composable
private fun PrimaryAction(
    snapshot: GattSnapshot,
    associationCount: Int,
    associationPending: Boolean,
    hasPendingTapWithoutApproval: Boolean,
    onCancelConnection: () -> Unit,
    onBeginAssociation: () -> Unit,
    onReconnect: () -> Unit,
    onConnect: () -> Unit,
) {
    val busy = snapshot.state in setOf(
        GattState.CONNECTING, GattState.DISCOVERING, GattState.SUBSCRIBING,
        GattState.PAIRING, GattState.VERIFYING_LINK, GattState.NEGOTIATING_PROTOCOL,
        GattState.SYNCHRONIZING,
    )
    if (busy) {
        FilledTonalButton(onClick = onCancelConnection, modifier = Modifier.fillMaxWidth().height(56.dp)) {
            Text("Cancel connection")
        }
    } else if (associationCount == 0 || hasPendingTapWithoutApproval) {
        Button(onClick = onBeginAssociation, enabled = !associationPending, modifier = Modifier.fillMaxWidth().height(56.dp)) {
            Text(if (associationPending) "Approve Note4 pairing…" else "Pair a Note4")
        }
    } else if (snapshot.state == GattState.READY) {
        FilledTonalButton(
            onClick = onReconnect,
            modifier = Modifier.fillMaxWidth().height(56.dp),
        ) { Text("Reconnect & sync time") }
    } else {
        Button(
            onClick = onConnect,
            enabled = !busy,
            modifier = Modifier.fillMaxWidth().height(56.dp),
        ) { Text(if (busy) "Connecting…" else "Connect") }
    }
}

@Composable
private fun ReadingProgressCard(
    progress: ReaderProgress,
    hasOfflineQueue: Boolean,
    readerNotice: String?,
    onResume: () -> Unit,
) {
    ElevatedCard(modifier = Modifier.fillMaxWidth()) {
        Column(Modifier.padding(20.dp)) {
            Text("Reading progress", style = MaterialTheme.typography.titleMedium)
            Spacer(Modifier.height(8.dp))
            Text(progress.bookId, style = MaterialTheme.typography.bodyLarge)
            Text("${progress.perMille / 10}.${progress.perMille % 10}% · ${if (progress.largeFont) 24 else 16} px")
            Spacer(Modifier.height(12.dp))
            FilledTonalButton(
                enabled = hasOfflineQueue,
                onClick = onResume,
            ) { Text("Resume this position") }
            readerNotice?.let { Text(it, style = MaterialTheme.typography.bodySmall) }
        }
    }
}

@Composable
private fun Diagnostics(value: GattSnapshot, associations: Int) {
    ElevatedCard(
        modifier = Modifier.fillMaxWidth(),
        colors = CardDefaults.elevatedCardColors(
            containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
        ),
    ) {
        Column(Modifier.padding(20.dp)) {
            Text("Connection details", style = MaterialTheme.typography.titleMedium)
            Spacer(Modifier.height(14.dp))
            DetailRow("Approved device", if (associations == 1) "Yes" else "$associations")
            HorizontalDivider(Modifier.padding(vertical = 10.dp))
            DetailRow("BLE transport", value.state.name.lowercase().replace('_', ' '))
            HorizontalDivider(Modifier.padding(vertical = 10.dp))
            DetailRow("Protocol", if (value.state == GattState.READY) "Negotiated" else "Not ready")
            HorizontalDivider(Modifier.padding(vertical = 10.dp))
            DetailRow("Received frames", value.receivedFrames.toString())
        }
    }
}

@Composable
private fun DetailRow(label: String, value: String) {
    Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
        Text(label, color = MaterialTheme.colorScheme.onSurfaceVariant)
        Text(value, fontWeight = FontWeight.Medium)
    }
}
