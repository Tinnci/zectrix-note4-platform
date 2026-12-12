package dev.note4.companion

import android.Manifest
import android.app.Activity
import android.app.PendingIntent
import android.companion.AssociationRequest
import android.bluetooth.le.ScanFilter
import android.companion.BluetoothLeDeviceFilter
import android.companion.CompanionDeviceManager
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.content.Intent
import android.content.IntentFilter
import android.nfc.NfcAdapter
import android.nfc.NfcManager
import android.os.Handler
import android.os.Looper
import androidx.activity.ComponentActivity
import androidx.activity.enableEdgeToEdge
import androidx.activity.SystemBarStyle
import androidx.activity.compose.setContent
import androidx.activity.result.IntentSenderRequest
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import java.util.regex.Pattern
import androidx.lifecycle.ViewModelProvider

class MainActivity : ComponentActivity() {
    companion object {
        private const val ASSOCIATION_RESULT_OK = Activity.RESULT_OK
    }

    private lateinit var transfers: CompanionTransferModel
    private var approvedDevices by mutableStateOf<List<String>>(emptyList())
    private var associationPending by mutableStateOf(false)
    private var pendingUpdates by mutableIntStateOf(0)
    private var snapshot by mutableStateOf(CompanionConnectionManager.snapshot())
    private var readingProgress by mutableStateOf<ReaderProgress?>(null)
    private var actionNotice by mutableStateOf<String?>(null)
    private var readerNotice by mutableStateOf<String?>(null)
    private var nfcAdapter: NfcAdapter? = null
    private var nfcPendingIntent: PendingIntent? = null
    private var nfcTechLists: Array<Array<String>> = arrayOf(arrayOf("android.nfc.tech.Ndef"))
    private var associationCount by mutableIntStateOf(0)
    private val connectionObserver: (GattSnapshot) -> Unit = { latest ->
        runOnUiThread {
            snapshot = latest
            refreshSyncState()
        }
    }
    private val associationLauncher = registerForActivityResult(
        ActivityResultContracts.StartIntentSenderForResult(),
    ) { result ->
        associationPending = false
        if (result.resultCode == ASSOCIATION_RESULT_OK) {
            @Suppress("DEPRECATION")
            val chosen = result.data?.getParcelableExtra<android.os.Parcelable>(CompanionDeviceManager.EXTRA_DEVICE)
            val address = when (chosen) {
                is android.bluetooth.BluetoothDevice -> chosen.address
                is android.bluetooth.le.ScanResult -> chosen.device.address
                else -> null
            }
            address?.let { CompanionConnectionManager.selectApproved(this, it) }
            refreshAssociations()
            observeApprovedDevice()
            connectApprovedDevice()
        } else {
            snapshot = actionSnapshot(GattState.IDLE, "Association cancelled")
        }
    }
    private val permissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions(),
    ) { results ->
        if (results.isNotEmpty() && results.values.all { it }) {
            if (approvedAddress() == null) beginAssociation() else connectApprovedDevice()
        } else snapshot = actionSnapshot(GattState.FAULT, "Allow Nearby devices, then try again")
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.light(android.graphics.Color.TRANSPARENT, android.graphics.Color.TRANSPARENT),
            navigationBarStyle = SystemBarStyle.light(android.graphics.Color.TRANSPARENT, android.graphics.Color.TRANSPARENT),
        )
        CompanionConnectionManager.initialize(this)
        transfers = ViewModelProvider(this)[CompanionTransferModel::class.java]
        nfcAdapter = (getSystemService(NFC_SERVICE) as? NfcManager)?.defaultAdapter
        nfcPendingIntent = PendingIntent.getActivity(
            this, 0, Intent(this, javaClass).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
            PendingIntent.FLAG_MUTABLE,
        )
        refreshAssociations()
        observeApprovedDevice()
        setContent {
            Note4CompanionScreen(
                snapshot = snapshot,
                associationCount = associationCount,
                associationPending = associationPending,
                approvedDevices = approvedDevices,
                hasPendingTapWithoutApproval = CompanionConnectionManager.pendingTapAddress() != null && approvedAddress() == null,
                actionNotice = actionNotice,
                readingProgress = readingProgress,
                readerNotice = readerNotice,
                transfers = transfers,
                hasOfflineQueue = CompanionConnectionManager.hasOfflineQueue(),
                pendingUpdates = pendingUpdates,
                onSelectDevice = { address ->
                    CompanionConnectionManager.stop()
                    CompanionConnectionManager.selectApproved(this@MainActivity, address)
                    refreshSyncState()
                    snapshot = actionSnapshot(GattState.IDLE, "Selected $address")
                },
                onCancelConnection = { CompanionConnectionManager.stop() },
                onBeginAssociation = ::beginAssociation,
                onReconnect = {
                    CompanionConnectionManager.stop()
                    connectApprovedDevice()
                },
                onConnect = ::connectApprovedDevice,
                onResumeReadingProgress = { progress ->
                    readerNotice = if (CompanionConnectionManager.sendReadingProgress(progress)) {
                        "Position queued. On Note4, choose Use phone position."
                    } else {
                        "Could not save the position. Please try again."
                    }
                    refreshSyncState()
                },
            )
        }
        if (savedInstanceState == null) handleNfcIntent(intent)
    }

    override fun onStart() {
        super.onStart()
        refreshAssociations()
        refreshSyncState()
        CompanionConnectionManager.observe(connectionObserver)
    }

    override fun onResume() {
        super.onResume()
        val adapter = nfcAdapter
        if (adapter != null) {
            val intent = nfcPendingIntent
            val filters = arrayOf(
                IntentFilter(NfcAdapter.ACTION_NDEF_DISCOVERED).apply {
                    addDataType(NfcEnrollmentParser.MIME_TYPE)
                },
            )
            if (intent != null) try {
                adapter.enableForegroundDispatch(this, intent, filters, nfcTechLists)
            } catch (_: IllegalStateException) { }
        }
    }

    override fun onPause() {
        try { nfcAdapter?.disableForegroundDispatch(this) } catch (_: IllegalStateException) { }
        super.onPause()
    }

    override fun onStop() {
        CompanionConnectionManager.removeObserver(connectionObserver)
        super.onStop()
    }

    private fun refreshSyncState() {
        readingProgress = CompanionConnectionManager.readingProgress()
        pendingUpdates = CompanionConnectionManager.pendingUpdates()
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        handleNfcIntent(intent)
    }

    private fun actionSnapshot(state: GattState, detail: String): GattSnapshot {
        actionNotice = detail
        return GattSnapshot(state, detail)
    }

    private fun handleNfcIntent(intent: Intent) {
        val enrollment = try { NfcEnrollmentIntents.read(intent) }
        catch (failure: Exception) {
            snapshot = actionSnapshot(GattState.FAULT, failure.message ?: "Malformed NFC message")
            return
        } ?: return
        try {
            if (enrollment.targetAddress() == null) {
                snapshot = actionSnapshot(GattState.FAULT, "This tag has no supported Note4 peripheral address")
                return
            }
            if (!CompanionConnectionManager.setEnrollmentProof(enrollment)) {
                snapshot = actionSnapshot(GattState.FAULT, "Could not prepare enrollment securely; tap again")
                return
            }
            snapshot = actionSnapshot(GattState.IDLE, "Note4 tap received. Approve this device and confirm its passkey.")
            if (approvedAddress() != null) connectApprovedDevice() else beginAssociation()
        } finally { enrollment.token.fill(0) }
    }

    private fun beginAssociation() {
        actionNotice = null
        if (associationPending || requestBluetoothPermissionsIfNeeded()) return
        val manager = getSystemService(CompanionDeviceManager::class.java)
        val target = CompanionConnectionManager.pendingTapAddress()
        val filter = BluetoothLeDeviceFilter.Builder().apply {
            if (target == null) setNamePattern(Pattern.compile("Note4"))
            else setScanFilter(ScanFilter.Builder().setDeviceAddress(target).build())
        }.build()
        val request = AssociationRequest.Builder()
            .addDeviceFilter(filter)
            .setSingleDevice(true)
            .build()
        val callback = object : CompanionDeviceManager.Callback() {
            @Suppress("DEPRECATION")
            @Deprecated("Used on Android 12")
            override fun onDeviceFound(intentSender: android.content.IntentSender) {
                if (Build.VERSION.SDK_INT < 33) launchAssociationChooser(intentSender)
            }

            override fun onAssociationPending(intentSender: android.content.IntentSender) {
                launchAssociationChooser(intentSender)
            }

            override fun onAssociationCreated(associationInfo: android.companion.AssociationInfo) {
                associationPending = false
                associationInfo.deviceMacAddress?.toString()?.let { CompanionConnectionManager.selectApproved(this@MainActivity, it) }
                refreshAssociations()
                observeApprovedDevice()
                connectApprovedDevice()
            }

            override fun onFailure(errorMessage: CharSequence?) {
                associationPending = false
                snapshot = actionSnapshot(
                    GattState.FAULT,
                    "Association failed: ${errorMessage ?: "unknown error"}",
                )
            }
        }
        associationPending = true
        try {
            if (Build.VERSION.SDK_INT >= 33) manager.associate(request, mainExecutor, callback)
            else {
                @Suppress("DEPRECATION")
                manager.associate(request, callback, Handler(Looper.getMainLooper()))
            }
        } catch (_: Exception) {
            associationPending = false
            snapshot = actionSnapshot(GattState.FAULT, "Turn on Bluetooth and retry pairing")
        }
    }

    private fun launchAssociationChooser(intentSender: android.content.IntentSender) {
        associationLauncher.launch(IntentSenderRequest.Builder(intentSender).build())
    }

    private fun requestBluetoothPermissionsIfNeeded(): Boolean {
        if (Build.VERSION.SDK_INT < 31) return false
        val required = arrayOf(Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT)
            .filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (required.isNotEmpty()) permissionLauncher.launch(required.toTypedArray())
        return required.isNotEmpty()
    }

    private fun connectApprovedDevice() {
        actionNotice = null
        if (Build.VERSION.SDK_INT >= 31 &&
            checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) != PackageManager.PERMISSION_GRANTED) {
            requestBluetoothPermissionsIfNeeded()
            return
        }
        val address = approvedAddress()
        if (address == null) {
            snapshot = actionSnapshot(GattState.IDLE, "Pair a Note4 to continue")
            return
        }
        CompanionConnectionManager.connectApproved(this, address)
    }

    @Suppress("DEPRECATION")
    private fun observeApprovedDevice() {
        if (Build.VERSION.SDK_INT < 31) return
        val address = approvedAddress() ?: return
        try {
            getSystemService(CompanionDeviceManager::class.java)
                .startObservingDevicePresence(address)
        } catch (_: Exception) {
            // Presence is an optimization. Explicit connect remains available.
        }
    }

    private fun refreshAssociations() {
        approvedDevices = ApprovedDevices.addresses(this)
        associationCount = approvedDevices.size
        approvedAddress()?.let { CompanionConnectionManager.selectApproved(this, it) }
    }

    private fun approvedAddress(): String? = selectApprovedPeer(ApprovedDevices.addresses(this),
        CompanionConnectionManager.pendingTapAddress(), CompanionConnectionManager.preferredAddress())
}
