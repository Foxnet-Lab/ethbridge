package ngo.xnet.ethbridge

import android.hardware.usb.UsbConfiguration
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbEndpoint
import android.hardware.usb.UsbInterface
import android.hardware.usb.UsbManager
import android.util.Log
import kotlinx.coroutines.delay
import java.nio.charset.StandardCharsets

data class CdcEcmClaimResult(
    val connection: UsbDeviceConnection,
    val ctrlInterface: UsbInterface?,
    val dataInterface: UsbInterface,
    val epInAddress: Int,
    val epOutAddress: Int,
    val maxPacketSize: Int,
    val protoMode: Int,
    val macBytes: ByteArray,
    val macIsHardware: Boolean
) {
    fun macString(): String = macBytes.joinToString(":") { "%02x".format(it) }

    fun releaseAndClose() {
        runCatching { connection.releaseInterface(dataInterface) }
        ctrlInterface?.let { runCatching { connection.releaseInterface(it) } }
        runCatching { connection.close() }
    }
}

data class CdcEcmConfig(
    val configuration: UsbConfiguration,
    val ctrlInterface: UsbInterface,
    val dataInterface: UsbInterface,
    val epIn: UsbEndpoint,
    val epOut: UsbEndpoint
)

data class R8152Config(
    val configuration: UsbConfiguration,
    val vendorInterface: UsbInterface,
    val epIn: UsbEndpoint,
    val epOut: UsbEndpoint
)

object CdcEcmUsbHelper {
    private const val TAG = "EthBridge"
    private val FALLBACK_MAC = byteArrayOf(0x02, 0x58, 0x4e, 0x45, 0x54, 0x01)

    /** Human-readable USB bus label derived from the actual device descriptor.
     *  bcdUSB (offset 2-3, little-endian) gives the USB spec revision; the
     *  bulk endpoint's maxPacketSize is the authoritative negotiated-speed
     *  signal (64 = Full Speed, 512 = High Speed, 1024 = SuperSpeed). */
    fun usbBusLabel(rawDescriptors: ByteArray?, maxPacketSize: Int): String {
        val bcdUsb = if (rawDescriptors != null && rawDescriptors.size >= 4) {
            (rawDescriptors[2].toInt() and 0xFF) or
                ((rawDescriptors[3].toInt() and 0xFF) shl 8)
        } else 0
        return when {
            maxPacketSize >= 1024 -> "USB 3.x (5 Gbps)"
            bcdUsb >= 0x0300 -> "USB 3.x (5 Gbps)"
            maxPacketSize == 512 -> "USB 2.0 (480 Mbps)"
            maxPacketSize == 64 -> "USB 1.1 (12 Mbps)"
            else -> "USB (speed unknown)"
        }
    }

    private fun isRealtekVendorAdapter(device: UsbDevice): Boolean {
        return (device.vendorId == 0x0bda && device.productId in setOf(0x8152, 0x8153, 0x8156, 0x8050)) ||
            (device.vendorId == 0x045e && device.productId == 0x07c6)
    }

    fun findCandidateDevice(usbManager: UsbManager): UsbDevice? {
        return usbManager.deviceList.values.firstOrNull {
            findR8152Config(it) != null || findCdcEcmConfig(it) != null
        }
    }

    fun findR8152Config(device: UsbDevice): R8152Config? {
        if (!isRealtekVendorAdapter(device)) return null
        for (cIdx in 0 until device.configurationCount) {
            val cfg = device.getConfiguration(cIdx)
            if (cfg.id != 1) continue
            for (iIdx in 0 until cfg.interfaceCount) {
                val iface = cfg.getInterface(iIdx)
                if (iface.interfaceClass == UsbConstants.USB_CLASS_VENDOR_SPEC &&
                    iface.interfaceSubclass == 255 &&
                    iface.endpointCount >= 2
                ) {
                    var foundIn: UsbEndpoint? = null
                    var foundOut: UsbEndpoint? = null
                    for (eIdx in 0 until iface.endpointCount) {
                        val ep = iface.getEndpoint(eIdx)
                        if (ep.type == UsbConstants.USB_ENDPOINT_XFER_BULK) {
                            if (ep.direction == UsbConstants.USB_DIR_IN) foundIn = ep
                            else if (ep.direction == UsbConstants.USB_DIR_OUT) foundOut = ep
                        }
                    }
                    if (foundIn != null && foundOut != null) {
                        return R8152Config(cfg, iface, foundIn, foundOut)
                    }
                }
            }
        }
        return null
    }

    fun findCdcEcmConfig(device: UsbDevice): CdcEcmConfig? {
        for (cIdx in 0 until device.configurationCount) {
            val cfg = device.getConfiguration(cIdx)
            var ctrl: UsbInterface? = null
            var data: UsbInterface? = null
            var epIn: UsbEndpoint? = null
            var epOut: UsbEndpoint? = null

            for (iIdx in 0 until cfg.interfaceCount) {
                val iface = cfg.getInterface(iIdx)
                if (iface.interfaceClass == UsbConstants.USB_CLASS_COMM &&
                    iface.interfaceSubclass == 6 &&
                    ctrl == null
                ) {
                    ctrl = iface
                } else if (iface.interfaceClass == UsbConstants.USB_CLASS_CDC_DATA &&
                    iface.endpointCount >= 2
                ) {
                    var foundIn: UsbEndpoint? = null
                    var foundOut: UsbEndpoint? = null
                    for (eIdx in 0 until iface.endpointCount) {
                        val ep = iface.getEndpoint(eIdx)
                        if (ep.type == UsbConstants.USB_ENDPOINT_XFER_BULK) {
                            if (ep.direction == UsbConstants.USB_DIR_IN) foundIn = ep
                            else if (ep.direction == UsbConstants.USB_DIR_OUT) foundOut = ep
                        }
                    }
                    if (foundIn != null && foundOut != null) {
                        data = iface
                        epIn = foundIn
                        epOut = foundOut
                    }
                }
            }

            if (ctrl != null && data != null && epIn != null && epOut != null) {
                return CdcEcmConfig(cfg, ctrl, data, epIn, epOut)
            }
        }
        return null
    }

    suspend fun openAndClaim(
        usbManager: UsbManager,
        device: UsbDevice,
        preferR8152: Boolean = true,
        onLog: (String) -> Unit
    ): CdcEcmClaimResult {
        val r8152 = if (preferR8152) findR8152Config(device) else null
        if (r8152 != null) {
            val conn = usbManager.openDevice(device)
                ?: throw IllegalStateException("openDevice() returned null for ${device.deviceName}")
            try {
                // Stay on Config 1 and claim once (detaches kernel r8152 without triggering
                // a USB bus reset / r8152-cfgselector).
                val claimed = conn.claimInterface(r8152.vendorInterface, true)
                onLog("Claimed Realtek Config 1 vendor interface (mode=R8152) -> $claimed")
                if (!claimed) {
                    throw IllegalStateException("claimInterface(Config 1) failed")
                }
                return CdcEcmClaimResult(
                    connection = conn,
                    ctrlInterface = null,
                    dataInterface = r8152.vendorInterface,
                    epInAddress = r8152.epIn.address,
                    epOutAddress = r8152.epOut.address,
                    maxPacketSize = r8152.epOut.maxPacketSize,
                    protoMode = EthBridgeNative.PROTO_R8152,
                    macBytes = FALLBACK_MAC.copyOf(),
                    macIsHardware = false
                )
            } catch (t: Throwable) {
                runCatching { conn.close() }
                throw t
            }
        }

        val ecm = findCdcEcmConfig(device)
            ?: throw IllegalStateException("No R8152 or CDC-ECM configuration on ${device.deviceName}")

        val conn = usbManager.openDevice(device)
            ?: throw IllegalStateException("openDevice() returned null for ${device.deviceName}")

        try {
            val cfgBuf = ByteArray(1)
            val getCfgRet = conn.controlTransfer(0x80, 0x08, 0, 0, cfgBuf, 1, 1000)
            val activeCfgId = if (getCfgRet == 1) (cfgBuf[0].toInt() and 0xFF) else -1
            onLog("Active USB config=$activeCfgId, target CDC-ECM config=${ecm.configuration.id}")

            if (activeCfgId != ecm.configuration.id) {
                for (cIdx in 0 until device.configurationCount) {
                    val cfg = device.getConfiguration(cIdx)
                    if (cfg.id == activeCfgId || activeCfgId < 0) {
                        for (iIdx in 0 until cfg.interfaceCount) {
                            val iface = cfg.getInterface(iIdx)
                            if (conn.claimInterface(iface, true)) {
                                conn.releaseInterface(iface)
                            }
                        }
                    }
                }

                val setCfgOk = conn.setConfiguration(ecm.configuration)
                onLog("setConfiguration(${ecm.configuration.id}) -> $setCfgOk")
                if (!setCfgOk) {
                    throw IllegalStateException("setConfiguration(${ecm.configuration.id}) failed")
                }
                repeat(10) {
                    delay(15)
                    val verifyBuf = ByteArray(1)
                    val got = conn.controlTransfer(0x80, 0x08, 0, 0, verifyBuf, 1, 200)
                    if (got == 1 && (verifyBuf[0].toInt() and 0xFF) == ecm.configuration.id) {
                        return@repeat
                    }
                }
            }

            val ctrlClaimed = conn.claimInterface(ecm.ctrlInterface, true)
            val dataClaimed = conn.claimInterface(ecm.dataInterface, true)
            onLog("claimInterface ctrl=$ctrlClaimed data=$dataClaimed")
            if (!ctrlClaimed || !dataClaimed) {
                throw IllegalStateException("Failed to claim CDC-ECM interfaces (ctrl=$ctrlClaimed, data=$dataClaimed)")
            }

            val setAltOk = conn.setInterface(ecm.dataInterface)
            onLog("setInterface(data alt=${ecm.dataInterface.alternateSetting}) -> $setAltOk")
            if (!setAltOk) {
                throw IllegalStateException("setInterface(${ecm.dataInterface.id} alt ${ecm.dataInterface.alternateSetting}) failed")
            }

            val hwMac = readCdcEcmMac(conn, ecm.configuration.id)
            val macBytes = hwMac ?: FALLBACK_MAC.copyOf()
            val macIsHw = hwMac != null
            val macStr = macBytes.joinToString(":") { "%02x".format(it) }
            onLog("Gateway MAC=$macStr (hw=$macIsHw)")

            val filter = if (macIsHw) 0x000E else 0x000F
            val filterRet = conn.controlTransfer(0x21, 0x43, filter, ecm.ctrlInterface.id, null, 0, 1000)
            onLog("SET_ETHERNET_PACKET_FILTER(0x${filter.toString(16)}) -> $filterRet")

            return CdcEcmClaimResult(
                connection = conn,
                ctrlInterface = ecm.ctrlInterface,
                dataInterface = ecm.dataInterface,
                epInAddress = ecm.epIn.address,
                epOutAddress = ecm.epOut.address,
                maxPacketSize = ecm.epOut.maxPacketSize,
                protoMode = EthBridgeNative.PROTO_CDC_ECM,
                macBytes = macBytes,
                macIsHardware = macIsHw
            )
        } catch (t: Throwable) {
            runCatching { conn.close() }
            throw t
        }
    }

    private fun readCdcEcmMac(conn: UsbDeviceConnection, targetCfgId: Int): ByteArray? {
        val raw = conn.rawDescriptors ?: return null
        var pos = 0
        var curCfgId = -1
        var iMacIdx = -1

        while (pos + 2 <= raw.size) {
            val len = raw[pos].toInt() and 0xFF
            if (len < 2 || pos + len > raw.size) break
            val type = raw[pos + 1].toInt() and 0xFF

            if (type == 0x02 && len >= 6) {
                curCfgId = raw[pos + 5].toInt() and 0xFF
            } else if (curCfgId == targetCfgId && type == 0x24 && len >= 4) {
                val subtype = raw[pos + 2].toInt() and 0xFF
                if (subtype == 0x0F) {
                    iMacIdx = raw[pos + 3].toInt() and 0xFF
                    break
                }
            }
            pos += len
        }

        if (iMacIdx <= 0) {
            Log.w(TAG, "iMacAddress not found in CDC Ethernet functional descriptor")
            return null
        }

        val strBuf = ByteArray(256)
        var n = conn.controlTransfer(0x80, 0x06, (0x03 shl 8) or iMacIdx, 0x0409, strBuf, strBuf.size, 1000)
        if (n < 4) {
            n = conn.controlTransfer(0x80, 0x06, (0x03 shl 8) or iMacIdx, 0x0000, strBuf, strBuf.size, 1000)
        }
        if (n < 4) return null

        val descLen = minOf(n, strBuf[0].toInt() and 0xFF)
        if (descLen < 4) return null
        val hex = String(strBuf, 2, descLen - 2, StandardCharsets.UTF_16LE)
            .replace(":", "")
            .replace("-", "")
            .trim()
        if (hex.length < 12) return null

        return try {
            ByteArray(6) { idx ->
                hex.substring(idx * 2, idx * 2 + 2).toInt(16).toByte()
            }
        } catch (e: Exception) {
            Log.w(TAG, "Failed to parse MAC string '$hex'", e)
            null
        }
    }
}
