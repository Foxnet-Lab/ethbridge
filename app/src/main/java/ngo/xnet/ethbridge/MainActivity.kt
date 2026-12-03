package ngo.xnet.ethbridge

import android.Manifest
import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.graphics.Color
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Bundle
import android.view.View
import android.widget.Button
import android.widget.Switch
import android.widget.TextView
import androidx.activity.SystemBarStyle
import androidx.activity.enableEdgeToEdge
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.lifecycle.lifecycleScope
import kotlinx.coroutines.launch
import java.util.Locale

class MainActivity : AppCompatActivity() {

    companion object {
        private const val ACTION_USB_PERMISSION = "ngo.xnet.ethbridge.USB_PERMISSION"
        private const val REQ_POST_NOTIFICATIONS = 1001
    }

    private lateinit var statusView: TextView
    private lateinit var usbView: TextView
    private lateinit var clientView: TextView
    private lateinit var statsView: TextView
    private lateinit var speedView: TextView
    private lateinit var logView: TextView
    private lateinit var toggleBtn: Button
    private lateinit var cellSwitch: Switch

    private val usbPermissionReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action == ACTION_USB_PERMISSION) {
                val granted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)
                val dev: UsbDevice? = if (Build.VERSION.SDK_INT >= 33) {
                    intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
                }
                EthTetherService.appendLog("USB permission result: granted=$granted dev=${dev?.deviceName}")
                if (granted && dev != null) {
                    startTetherService(dev)
                }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.dark(Color.TRANSPARENT),
            navigationBarStyle = SystemBarStyle.dark(Color.TRANSPARENT)
        )
        setContentView(R.layout.activity_main)

        val rootContainer = findViewById<View>(R.id.rootContainer)
        val baseLeft = rootContainer.paddingLeft
        val baseTop = rootContainer.paddingTop
        val baseRight = rootContainer.paddingRight
        val baseBottom = rootContainer.paddingBottom
        ViewCompat.setOnApplyWindowInsetsListener(rootContainer) { v, insets ->
            val bars = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            v.setPadding(
                baseLeft + bars.left,
                baseTop + bars.top,
                baseRight + bars.right,
                baseBottom + bars.bottom
            )
            insets
        }

        statusView = findViewById(R.id.tvStatus)
        usbView = findViewById(R.id.tvUsb)
        clientView = findViewById(R.id.tvClient)
        statsView = findViewById(R.id.tvStats)
        speedView = findViewById(R.id.tvSpeed)
        logView = findViewById(R.id.tvLog)
        toggleBtn = findViewById(R.id.btnToggle)
        cellSwitch = findViewById(R.id.switchCellular)

        cellSwitch.setOnCheckedChangeListener { _, isChecked ->
            if (EthTetherService.state.value.running) {
                startService(Intent(this@MainActivity, EthTetherService::class.java).apply {
                    action = EthTetherService.ACTION_SET_MODE
                    putExtra(EthTetherService.EXTRA_CELLULAR, isChecked)
                })
            }
        }

        toggleBtn.setOnClickListener {
            if (EthTetherService.state.value.running) {
                startService(Intent(this@MainActivity, EthTetherService::class.java).apply {
                    action = EthTetherService.ACTION_STOP
                })
            } else {
                requestAndStart()
            }
        }

        val filter = IntentFilter(ACTION_USB_PERMISSION)
        if (Build.VERSION.SDK_INT >= 33) {
            registerReceiver(usbPermissionReceiver, filter, RECEIVER_NOT_EXPORTED)
        } else {
            @Suppress("UnspecifiedRegisterReceiverFlag")
            registerReceiver(usbPermissionReceiver, filter)
        }

        requestNotificationPermissionIfNeeded()

        lifecycleScope.launch {
            EthTetherService.state.collect { st ->
                statusView.text = if (st.running) {
                    "Active • 10.200.0.1/24 • fd00:c800::1/64"
                } else {
                    getString(R.string.state_stopped)
                }
                statusView.setTextColor(
                    ContextCompat.getColor(
                        this@MainActivity,
                        if (st.running) R.color.accent_green else R.color.text_secondary
                    )
                )
                toggleBtn.setText(if (st.running) R.string.btn_stop else R.string.btn_start)
                usbView.text = if (st.deviceName.isNotBlank()) {
                    "${st.deviceName} • GW ${st.gatewayMac} • ${st.upstreamStatus}"
                } else {
                    getString(R.string.usb_none)
                }
                clientView.text = st.clientInfo.ifBlank { getString(R.string.client_waiting) }
                statsView.text =
                    "USB RX: ${st.usbRxPkts} pkts (${st.usbRxBytes} B)  |  TX: ${st.usbTxPkts} pkts (${st.usbTxBytes} B)\n" +
                    "TUN TX: ${st.tunTxPkts} pkts (${st.tunTxBytes} B)  |  RX: ${st.tunRxPkts} pkts (${st.tunRxBytes} B)"
                speedView.text = buildString {
                    append(String.format(Locale.US, "Live: ↓ %.1f Mbps  ↑ %.1f Mbps", st.txMbps, st.rxMbps))
                    if (st.lastDlMbps > 0.0 || st.lastUlMbps > 0.0) {
                        append(String.format(Locale.US, "  |  Bench: ↓ %.1f  ↑ %.1f Mbps", st.lastDlMbps, st.lastUlMbps))
                    }
                    if (st.running) {
                        append("\nSpeedtest: http://10.200.0.1:5201  |  raw :5202 / :5203")
                    }
                }
                logView.text = st.logs.joinToString("\n")
            }
        }

        handleIntent(intent)
    }

    private fun requestNotificationPermissionIfNeeded() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) !=
                PackageManager.PERMISSION_GRANTED
            ) {
                requestPermissions(
                    arrayOf(Manifest.permission.POST_NOTIFICATIONS),
                    REQ_POST_NOTIFICATIONS
                )
            }
        }
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == REQ_POST_NOTIFICATIONS) {
            val granted = grantResults.firstOrNull() == PackageManager.PERMISSION_GRANTED
            EthTetherService.appendLog("POST_NOTIFICATIONS permission granted=$granted")
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        handleIntent(intent)
    }

    private fun handleIntent(intent: Intent?) {
        if (intent == null) return
        if (intent.action == UsbManager.ACTION_USB_DEVICE_ATTACHED ||
            intent.getBooleanExtra("autostart", false)
        ) {
            requestAndStart()
        }
    }

    private fun requestAndStart() {
        val usbManager = getSystemService(USB_SERVICE) as UsbManager
        val dev = CdcEcmUsbHelper.findCandidateDevice(usbManager)
        if (dev == null) {
            EthTetherService.appendLog("No USB Ethernet adapter attached")
            return
        }
        if (usbManager.hasPermission(dev)) {
            startTetherService(dev)
        } else {
            EthTetherService.appendLog("Requesting USB permission for ${dev.deviceName}")
            val pi = PendingIntent.getBroadcast(
                this,
                0,
                Intent(ACTION_USB_PERMISSION).setPackage(packageName),
                PendingIntent.FLAG_MUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
            )
            usbManager.requestPermission(dev, pi)
        }
    }

    private fun startTetherService(dev: UsbDevice) {
        val svcIntent = Intent(this, EthTetherService::class.java).apply {
            action = EthTetherService.ACTION_START
            putExtra(EthTetherService.EXTRA_DEVICE, dev)
            putExtra(EthTetherService.EXTRA_CELLULAR, cellSwitch.isChecked)
        }
        startForegroundService(svcIntent)
    }

    override fun onDestroy() {
        runCatching { unregisterReceiver(usbPermissionReceiver) }
        super.onDestroy()
    }
}
