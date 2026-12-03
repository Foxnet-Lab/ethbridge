package ngo.xnet.ethbridge

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ServiceInfo
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import android.os.SystemClock
import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.io.ByteArrayOutputStream
import java.io.File
import java.net.Inet4Address
import java.net.Inet6Address
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

data class BridgeUiState(
    val running: Boolean = false,
    val upstreamModeCellular: Boolean = true,
    val upstreamNetHandle: Long = 0L,
    val upstreamStatus: String = "Idle",
    val deviceName: String = "No adapter",
    val gatewayMac: String = "-",
    val clientInfo: String = "Waiting for DHCP",
    val usbRxPkts: Long = 0,
    val usbRxBytes: Long = 0,
    val usbTxPkts: Long = 0,
    val usbTxBytes: Long = 0,
    val tunTxPkts: Long = 0,
    val tunTxBytes: Long = 0,
    val tunRxPkts: Long = 0,
    val tunRxBytes: Long = 0,
    val rxMbps: Double = 0.0,
    val txMbps: Double = 0.0,
    val lastDlMbps: Double = 0.0,
    val lastUlMbps: Double = 0.0,
    val logs: List<String> = emptyList()
)

class EthTetherService : Service() {

    companion object {
        private const val TAG = "EthBridge"
        private const val CHANNEL_ID = "ethbridge_channel"
        private const val NOTIF_ID = 101

        const val ACTION_START = "ngo.xnet.ethbridge.START"
        const val ACTION_STOP = "ngo.xnet.ethbridge.STOP"
        const val ACTION_SET_MODE = "ngo.xnet.ethbridge.SET_MODE"
        const val EXTRA_DEVICE = "device"
        const val EXTRA_CELLULAR = "cellular"

        private val _state = MutableStateFlow(BridgeUiState())
        val state: StateFlow<BridgeUiState> = _state.asStateFlow()

        fun appendLog(msg: String) {
            Log.i(TAG, msg)
            val cur = _state.value
            val updated = (cur.logs + msg).takeLast(40)
            _state.value = cur.copy(logs = updated)
        }
    }

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private var statsJob: Job? = null
    private var claimResult: CdcEcmClaimResult? = null
    private var activeDeviceName: String? = null
    private var wakeLock: PowerManager.WakeLock? = null
    private var netCallback: ConnectivityManager.NetworkCallback? = null
    private var defaultNetCallback: ConnectivityManager.NetworkCallback? = null
    private var cellularMode = true
    @Volatile
    private var currentCellHandle = 0L
    @Volatile
    private var currentCellNetwork: Network? = null

    private val detachReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action == UsbManager.ACTION_USB_DEVICE_DETACHED) {
                val dev: UsbDevice? = if (Build.VERSION.SDK_INT >= 33) {
                    intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
                }
                if (dev != null && dev.deviceName == activeDeviceName) {
                    appendLog("USB device detached: ${dev.deviceName}")
                    stopBridge()
                    stopSelf()
                }
            }
        }
    }

    override fun onCreate() {
        super.onCreate()
        createNotificationChannel()
        val filter = IntentFilter(UsbManager.ACTION_USB_DEVICE_DETACHED)
        if (Build.VERSION.SDK_INT >= 33) {
            registerReceiver(detachReceiver, filter, RECEIVER_NOT_EXPORTED)
        } else {
            @Suppress("UnspecifiedRegisterReceiverFlag")
            registerReceiver(detachReceiver, filter)
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP -> {
                stopBridge()
                stopSelf()
                return START_NOT_STICKY
            }
            ACTION_SET_MODE -> {
                cellularMode = intent.getBooleanExtra(EXTRA_CELLULAR, true)
                _state.value = _state.value.copy(upstreamModeCellular = cellularMode)
                if (cellularMode) {
                    EthBridgeNative.nativeSetUpstreamNetwork(currentCellHandle)
                    pushUpstreamDns(currentCellNetwork)
                    _state.value = _state.value.copy(
                        upstreamNetHandle = currentCellHandle,
                        upstreamStatus = if (currentCellHandle != 0L) "Cellular ($currentCellHandle)" else "Waiting for cellular"
                    )
                } else {
                    EthBridgeNative.nativeSetUpstreamNetwork(0L)
                    val cm = getSystemService(CONNECTIVITY_SERVICE) as ConnectivityManager
                    pushUpstreamDns(cm.activeNetwork)
                    _state.value = _state.value.copy(
                        upstreamNetHandle = 0L,
                        upstreamStatus = "Auto (system default)"
                    )
                }
                appendLog("Upstream mode -> ${if (cellularMode) "CELLULAR" else "AUTO"}")
                return START_STICKY
            }
            ACTION_START -> {
                cellularMode = intent.getBooleanExtra(EXTRA_CELLULAR, true)
                val dev: UsbDevice? = if (Build.VERSION.SDK_INT >= 33) {
                    intent.getParcelableExtra(EXTRA_DEVICE, UsbDevice::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(EXTRA_DEVICE)
                }
                startForegroundWithNotification("Starting EthBridge...")
                scope.launch { startBridge(dev) }
                return START_STICKY
            }
            else -> return START_NOT_STICKY
        }
    }

    private suspend fun startBridge(requestedDevice: UsbDevice?) {
        if (_state.value.running) {
            appendLog("Bridge already running")
            return
        }

        val usbManager = getSystemService(USB_SERVICE) as UsbManager
        val device = requestedDevice ?: CdcEcmUsbHelper.findCandidateDevice(usbManager)
        if (device == null) {
            appendLog("No CDC-ECM USB Ethernet adapter found")
            stopSelf()
            return
        }
        if (!usbManager.hasPermission(device)) {
            appendLog("Missing USB permission for ${device.deviceName}")
            stopSelf()
            return
        }

        acquireWakeLock()
        val cellLatch = registerCellularCallback()
        if (cellularMode) {
            cellLatch.await(1500, TimeUnit.MILLISECONDS)
        }

        var claim = try {
            CdcEcmUsbHelper.openAndClaim(usbManager, device) { msg -> appendLog(msg) }
        } catch (t: Throwable) {
            appendLog("USB claim failed: ${t.message}")
            releaseAll()
            stopSelf()
            return
        }

        claimResult = claim
        activeDeviceName = device.deviceName

        val cm = getSystemService(CONNECTIVITY_SERVICE) as ConnectivityManager
        pushUpstreamDns(if (cellularMode) currentCellNetwork else cm.activeNetwork)

        val cfgFile = writeTunnelConfig()
        val initialHandle = if (cellularMode) currentCellHandle else 0L
        var rc = EthBridgeNative.nativeStart(
            configPath = cfgFile.absolutePath,
            usbFd = claim.connection.fileDescriptor,
            epIn = claim.epInAddress,
            epOut = claim.epOutAddress,
            maxPacketSize = claim.maxPacketSize,
            protoMode = claim.protoMode,
            gwMac = claim.macBytes,
            netHandle = initialHandle
        )

        if (rc == -5 && claim.protoMode == EthBridgeNative.PROTO_R8152 &&
            CdcEcmUsbHelper.findCdcEcmConfig(device) != null
        ) {
            appendLog("R8152 userspace init failed (rc=-5); falling back to CDC-ECM")
            claim.releaseAndClose()
            claimResult = null
            claim = try {
                CdcEcmUsbHelper.openAndClaim(usbManager, device, preferR8152 = false) { msg -> appendLog(msg) }
            } catch (t: Throwable) {
                appendLog("CDC-ECM fallback claim failed: ${t.message}")
                releaseAll()
                stopSelf()
                return
            }
            claimResult = claim
            rc = EthBridgeNative.nativeStart(
                configPath = cfgFile.absolutePath,
                usbFd = claim.connection.fileDescriptor,
                epIn = claim.epInAddress,
                epOut = claim.epOutAddress,
                maxPacketSize = claim.maxPacketSize,
                protoMode = claim.protoMode,
                gwMac = claim.macBytes,
                netHandle = initialHandle
            )
        }

        if (rc != 0) {
            appendLog("nativeStart failed with rc=$rc")
            stopBridge()
            stopSelf()
            return
        }

        val gwMacStr = EthBridgeNative.nativeGetGatewayMac()
        val busLabel = when {
            claim.maxPacketSize >= 1024 -> "USB 3.0 5G"
            claim.maxPacketSize == 512 -> "USB 2.0 480M"
            else -> "USB 1.1"
        }
        val devLabel = "${device.manufacturerName ?: ""} ${device.productName ?: device.deviceName}".trim() + " ($busLabel)"
        _state.value = _state.value.copy(
            running = true,
            upstreamModeCellular = cellularMode,
            upstreamNetHandle = initialHandle,
            upstreamStatus = if (!cellularMode) "Auto (system default)" else if (initialHandle != 0L) "Cellular ($initialHandle)" else "Waiting for cellular",
            deviceName = devLabel,
            gatewayMac = gwMacStr
        )
        appendLog("EthBridge started on $devLabel (mode=${claim.protoMode}, gwMac=$gwMacStr, epIn=0x${claim.epInAddress.toString(16)}, epOut=0x${claim.epOutAddress.toString(16)}, mps=${claim.maxPacketSize})")
        updateNotification("EthBridge active • 10.200.0.1/24 • fd00:c800::1/64")

        statsJob = scope.launch {
            var prevRxBytes = 0L
            var prevTxBytes = 0L
            var prevTimeMs = SystemClock.elapsedRealtime()
            while (isActive && _state.value.running) {
                val stats = EthBridgeNative.nativeGetStats()
                val client = EthBridgeNative.nativeGetClientInfo()
                val speed = EthBridgeNative.nativeGetSpeedtestStats()
                val nowMs = SystemClock.elapsedRealtime()
                val dtMs = (nowMs - prevTimeMs).coerceAtLeast(1L)
                if (stats.size >= 8) {
                    val rxBytes = stats[1]
                    val txBytes = stats[3]
                    val rxMbps = ((rxBytes - prevRxBytes).coerceAtLeast(0L) * 8.0) / (dtMs * 1000.0)
                    val txMbps = ((txBytes - prevTxBytes).coerceAtLeast(0L) * 8.0) / (dtMs * 1000.0)
                    prevRxBytes = rxBytes
                    prevTxBytes = txBytes
                    prevTimeMs = nowMs
                    _state.value = _state.value.copy(
                        clientInfo = client,
                        usbRxPkts = stats[0],
                        usbRxBytes = rxBytes,
                        usbTxPkts = stats[2],
                        usbTxBytes = txBytes,
                        tunTxPkts = stats[4],
                        tunTxBytes = stats[5],
                        tunRxPkts = stats[6],
                        tunRxBytes = stats[7],
                        rxMbps = rxMbps,
                        txMbps = txMbps,
                        lastDlMbps = speed.getOrElse(0) { 0.0 },
                        lastUlMbps = speed.getOrElse(1) { 0.0 }
                    )
                }
                delay(1000)
            }
        }
    }

    private fun stopBridge() {
        statsJob?.cancel()
        statsJob = null
        if (_state.value.running) {
            EthBridgeNative.nativeStop()
        }
        releaseAll()
        _state.value = _state.value.copy(
            running = false,
            clientInfo = "Stopped",
            upstreamStatus = "Idle",
            rxMbps = 0.0,
            txMbps = 0.0
        )
        appendLog("EthBridge stopped")
    }

    private fun releaseAll() {
        claimResult?.releaseAndClose()
        claimResult = null
        activeDeviceName = null
        unregisterCellularCallback()
        releaseWakeLock()
    }

    private fun registerCellularCallback(): CountDownLatch {
        unregisterCellularCallback()
        val latch = CountDownLatch(1)
        val cm = getSystemService(CONNECTIVITY_SERVICE) as ConnectivityManager
        val req = NetworkRequest.Builder()
            .addTransportType(NetworkCapabilities.TRANSPORT_CELLULAR)
            .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
            .build()

        val cb = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                val h = network.networkHandle
                currentCellHandle = h
                currentCellNetwork = network
                appendLog("Cellular network available: handle=$h")
                if (cellularMode) {
                    EthBridgeNative.nativeSetUpstreamNetwork(h)
                    pushUpstreamDns(network)
                    _state.value = _state.value.copy(
                        upstreamNetHandle = h,
                        upstreamStatus = "Cellular ($h)"
                    )
                }
                latch.countDown()
            }

            override fun onLinkPropertiesChanged(network: Network, linkProperties: LinkProperties) {
                if (network.networkHandle == currentCellHandle && cellularMode) {
                    pushUpstreamDns(network, linkProperties)
                }
            }

            override fun onLost(network: Network) {
                if (network.networkHandle == currentCellHandle) {
                    currentCellHandle = 0L
                    currentCellNetwork = null
                    appendLog("Cellular network lost")
                    if (cellularMode) {
                        EthBridgeNative.nativeSetUpstreamNetwork(0L)
                        pushUpstreamDns(null)
                        _state.value = _state.value.copy(
                            upstreamNetHandle = 0L,
                            upstreamStatus = "Cellular lost"
                        )
                    }
                }
            }
        }
        netCallback = cb
        val defCb = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                if (!cellularMode) pushUpstreamDns(network)
            }

            override fun onLinkPropertiesChanged(network: Network, linkProperties: LinkProperties) {
                if (!cellularMode) pushUpstreamDns(network, linkProperties)
            }
        }
        defaultNetCallback = defCb
        try {
            cm.requestNetwork(req, cb)
            cm.registerDefaultNetworkCallback(defCb)
        } catch (t: Throwable) {
            appendLog("requestNetwork(CELLULAR) failed: ${t.message}")
            latch.countDown()
        }
        return latch
    }

    private fun unregisterCellularCallback() {
        val cb = netCallback
        netCallback = null
        val defCb = defaultNetCallback
        defaultNetCallback = null
        currentCellHandle = 0L
        currentCellNetwork = null
        val cm = getSystemService(CONNECTIVITY_SERVICE) as ConnectivityManager
        cb?.let { runCatching { cm.unregisterNetworkCallback(it) } }
        defCb?.let { runCatching { cm.unregisterNetworkCallback(it) } }
    }

    private fun pushUpstreamDns(network: Network?, preloadedLp: LinkProperties? = null) {
        val cm = getSystemService(CONNECTIVITY_SERVICE) as ConnectivityManager
        val lp = preloadedLp ?: network?.let { runCatching { cm.getLinkProperties(it) }.getOrNull() }
        val dns4Out = ByteArrayOutputStream()
        val dns6Out = ByteArrayOutputStream()
        val v4Names = mutableListOf<String>()
        val v6Names = mutableListOf<String>()

        lp?.dnsServers?.forEach { addr ->
            if (addr.isLoopbackAddress || addr.isAnyLocalAddress || addr.isLinkLocalAddress) {
                return@forEach
            }
            when (addr) {
                is Inet4Address -> if (v4Names.size < 2) {
                    dns4Out.write(addr.address)
                    addr.hostAddress?.let { v4Names.add(it) }
                }
                is Inet6Address -> if (v6Names.size < 2) {
                    dns6Out.write(addr.address)
                    addr.hostAddress?.let { v6Names.add(it) }
                }
            }
        }

        EthBridgeNative.nativeSetDnsServers(dns4Out.toByteArray(), dns6Out.toByteArray())
        appendLog("Upstream DNS -> v4=${v4Names.ifEmpty { listOf("fallback") }} v6=${v6Names.ifEmpty { listOf("fallback") }}")
    }

    private fun writeTunnelConfig(): File {
        val file = File(cacheDir, "hev-socks5-tunnel.yaml")
        file.writeText(
            """
            tunnel:
              mtu: 1500
              ipv4: 10.200.0.1
              ipv6: 'fd00:c800::1'

            socks5:
              port: 0
              address: '0.0.0.0'

            misc:
              log-file: stderr
              log-level: warn
              connect-timeout: 10000
              tcp-read-write-timeout: 300000
              udp-read-write-timeout: 60000
              task-stack-size: 86016
            """.trimIndent() + "\n"
        )
        return file
    }

    private fun acquireWakeLock() {
        if (wakeLock == null) {
            val pm = getSystemService(POWER_SERVICE) as PowerManager
            wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "EthBridge::TetherLock").apply {
                setReferenceCounted(false)
                acquire()
            }
        }
    }

    private fun releaseWakeLock() {
        wakeLock?.let {
            if (it.isHeld) it.release()
        }
        wakeLock = null
    }

    private fun createNotificationChannel() {
        val nm = getSystemService(NotificationManager::class.java)
        val ch = NotificationChannel(
            CHANNEL_ID,
            "EthBridge Tether",
            NotificationManager.IMPORTANCE_LOW
        )
        nm.createNotificationChannel(ch)
    }

    private fun buildNotification(text: String): Notification {
        val pi = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        return Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("EthBridge")
            .setContentText(text)
            .setSmallIcon(R.drawable.ic_notif_ethbridge)
            .setContentIntent(pi)
            .setOngoing(true)
            .build()
    }

    private fun startForegroundWithNotification(text: String) {
        val notif = buildNotification(text)
        if (Build.VERSION.SDK_INT >= 29) {
            startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE)
        } else {
            startForeground(NOTIF_ID, notif)
        }
    }

    private fun updateNotification(text: String) {
        val nm = getSystemService(NotificationManager::class.java)
        nm.notify(NOTIF_ID, buildNotification(text))
    }

    override fun onDestroy() {
        stopBridge()
        runCatching { unregisterReceiver(detachReceiver) }
        scope.cancel()
        super.onDestroy()
    }
}
