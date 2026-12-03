package ngo.xnet.ethbridge

object EthBridgeNative {
    const val PROTO_CDC_ECM = 0
    const val PROTO_R8152 = 1

    init {
        System.loadLibrary("ethbridge")
    }

    external fun nativeStart(
        configPath: String,
        usbFd: Int,
        epIn: Int,
        epOut: Int,
        maxPacketSize: Int,
        protoMode: Int,
        gwMac: ByteArray,
        netHandle: Long
    ): Int

    external fun nativeStop()

    external fun nativeSetUpstreamNetwork(netHandle: Long)

    external fun nativeGetStats(): LongArray

    external fun nativeGetClientInfo(): String

    external fun nativeGetGatewayMac(): String

    external fun nativeSetDnsServers(dns4Bytes: ByteArray, dns6Bytes: ByteArray)

    external fun nativeGetSpeedtestStats(): DoubleArray
}
