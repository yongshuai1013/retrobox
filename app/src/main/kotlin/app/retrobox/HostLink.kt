package app.retrobox

import android.Manifest
import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothClass
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothManager
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.net.Network
import android.net.NetworkCapabilities
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.widget.Toast
import app.retrobox.core.GuestRunner
import java.net.Inet4Address

/**
 * 手機這一側的「無線硬體」：把目前的網路告訴 radiod，並替客體用手機的
 * 藍牙搜尋與配對裝置。所有方法都在主執行緒上執行。
 */
class HostLink(private val context: Context, private val runner: GuestRunner) {
    private val main = Handler(Looper.getMainLooper())
    private val connectivity = context.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
    private var network: Network? = null
    private var capabilities: NetworkCapabilities? = null
    private var links: LinkProperties? = null
    private var callback: ConnectivityManager.NetworkCallback? = null
    private var receiver: BroadcastReceiver? = null
    private var scanning = false
    private val pairing = HashSet<String>()
    private var closed = false

    fun start() {
        runner.radioListener = { line -> main.post { if (!closed) handle(line) } }
        val cb = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(n: Network) = update {
                network = n
                capabilities = connectivity.getNetworkCapabilities(n)
                links = connectivity.getLinkProperties(n)
            }

            override fun onCapabilitiesChanged(n: Network, c: NetworkCapabilities) = update {
                network = n
                capabilities = c
            }

            override fun onLinkPropertiesChanged(n: Network, l: LinkProperties) = update {
                network = n
                links = l
            }

            override fun onLost(n: Network) = update {
                if (n == network) {
                    network = null
                    capabilities = null
                    links = null
                }
            }
        }
        connectivity.registerDefaultNetworkCallback(cb)
        callback = cb
        // 沒有任何網路時不會有回呼，先送一次目前狀態。
        sendNetwork()
    }

    fun close() {
        closed = true
        runner.radioListener = null
        callback?.let { connectivity.unregisterNetworkCallback(it) }
        callback = null
        stopScan()
        receiver?.let { context.unregisterReceiver(it) }
        receiver = null
        if (permissionWanted === this) permissionWanted = null
    }

    /** 使用者改了「客體連網」設定。 */
    fun refresh() = main.post { if (!closed) sendNetwork() }

    private fun update(change: () -> Unit) {
        main.post {
            if (closed) return@post
            change()
            sendNetwork()
        }
    }

    private fun sendNetwork() {
        val allowed = Guests.networkAllowed(context)
        val caps = capabilities
        val online = allowed && network != null &&
            caps?.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) != false
        val dns = links?.dnsServers?.filterIsInstance<Inet4Address>()?.mapNotNull { it.hostAddress }.orEmpty()
        val line = StringBuilder("net online=").append(if (online) 1 else 0)
            .append(" dns=").append(dns.joinToString(","))
        if (caps?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true) appendWifi(line)
        else line.append(" ssid=RetroBox rssi=-55 speed=72 freq=2437")
        runner.radioSend(line.toString())
    }

    /** 手機的 WiFi 名稱要有定位權限才讀得到，沒有就用「RetroBox」。 */
    @Suppress("DEPRECATION")
    private fun appendWifi(line: StringBuilder) {
        val wifi = context.applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        val info = wifi.connectionInfo ?: return
        val ssid = info.ssid?.removeSurrounding("\"").orEmpty()
        val known = ssid.isNotEmpty() && ssid != "<unknown ssid>" && ssid != "0x"
        line.append(" ssid=").append(encode(if (known) ssid else "RetroBox"))
        val bssid = info.bssid
        if (bssid != null && bssid != "02:00:00:00:00:00") line.append(" bssid=").append(bssid)
        if (info.rssi < 0 && info.rssi > -127) line.append(" rssi=").append(info.rssi)
        if (info.linkSpeed > 0) line.append(" speed=").append(info.linkSpeed)
        if (info.frequency > 0) line.append(" freq=").append(info.frequency)
    }

    private fun handle(line: String) {
        val words = line.split(' ')
        if (words.firstOrNull() != "bt") return
        val args = words.drop(2).associate { it.substringBefore('=') to it.substringAfter('=', "") }
        when (words.getOrNull(1)) {
            "scan" -> if (words.getOrNull(2) == "on") startScan() else stopScan()
            "pair" -> args["addr"]?.let { pair(it) }
        }
    }

    // ------------------------------------------------------------ 藍牙

    private val adapter: BluetoothAdapter?
        get() = (context.getSystemService(Context.BLUETOOTH_SERVICE) as? BluetoothManager)?.adapter

    /** 缺權限時請畫面向使用者要；回傳目前是否已有權限。 */
    private fun checkPermissions(retry: () -> Unit): Boolean {
        val missing = bluetoothPermissions().filter {
            context.checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED
        }
        if (missing.isEmpty()) return true
        pendingRetry = retry
        permissionWanted = this
        Guests.notifyListeners()
        return false
    }

    private var pendingRetry: (() -> Unit)? = null

    fun onPermissionResult() {
        permissionWanted = null
        val retry = pendingRetry ?: return
        pendingRetry = null
        val granted = bluetoothPermissions().all {
            context.checkSelfPermission(it) == PackageManager.PERMISSION_GRANTED
        }
        if (granted) retry() else {
            toast(R.string.bt_permission_denied)
            runner.radioSend("bt scandone")
        }
    }

    /** 手機藍牙可用且已有權限時回傳 adapter。 */
    private fun usableAdapter(retry: () -> Unit): BluetoothAdapter? {
        if (!checkPermissions(retry)) return null
        val a = adapter
        if (a == null || !a.isEnabled) {
            toast(R.string.bt_host_off)
            return null
        }
        return a
    }

    @SuppressLint("MissingPermission")
    private fun startScan() {
        val a = usableAdapter { startScan() }
        if (a == null) {
            if (permissionWanted == null) runner.radioSend("bt scandone")
            return
        }
        register()
        a.name?.let { runner.radioSend("bt name name=" + encode(it)) }
        a.cancelDiscovery()
        scanning = a.startDiscovery()
        if (!scanning) runner.radioSend("bt scandone")
    }

    @SuppressLint("MissingPermission")
    private fun stopScan() {
        if (!scanning) return
        scanning = false
        runCatching { adapter?.cancelDiscovery() }
    }

    @SuppressLint("MissingPermission")
    private fun pair(address: String) {
        val a = usableAdapter { pair(address) }
        val device = a?.let { runCatching { it.getRemoteDevice(address) }.getOrNull() }
        if (device == null) {
            if (permissionWanted == null) runner.radioSend("bt bonded addr=$address ok=0")
            return
        }
        register()
        stopScan()
        if (device.bondState == BluetoothDevice.BOND_BONDED) {
            runner.radioSend("bt bonded addr=$address ok=1")
            return
        }
        pairing.add(address)
        if (device.bondState != BluetoothDevice.BOND_BONDING && !device.createBond()) {
            pairing.remove(address)
            runner.radioSend("bt bonded addr=$address ok=0")
        }
    }

    private fun register() {
        if (receiver != null) return
        val r = object : BroadcastReceiver() {
            override fun onReceive(c: Context, intent: Intent) = onBluetooth(intent)
        }
        val filter = IntentFilter().apply {
            addAction(BluetoothDevice.ACTION_FOUND)
            addAction(BluetoothDevice.ACTION_NAME_CHANGED)
            addAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED)
            addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED)
        }
        // 這些是系統的受保護廣播，由藍牙 App 發出，需要 EXPORTED 才收得到。
        if (Build.VERSION.SDK_INT >= 33) context.registerReceiver(r, filter, Context.RECEIVER_EXPORTED)
        else context.registerReceiver(r, filter)
        receiver = r
    }

    @SuppressLint("MissingPermission")
    @Suppress("DEPRECATION")
    private fun onBluetooth(intent: Intent) {
        if (closed) return
        if (intent.action == BluetoothAdapter.ACTION_DISCOVERY_FINISHED) {
            if (scanning) {
                scanning = false
                runner.radioSend("bt scandone")
            }
            return
        }
        val device = intent.getParcelableExtra<BluetoothDevice>(BluetoothDevice.EXTRA_DEVICE) ?: return
        if (intent.action == BluetoothDevice.ACTION_BOND_STATE_CHANGED) {
            val state = intent.getIntExtra(BluetoothDevice.EXTRA_BOND_STATE, BluetoothDevice.BOND_NONE)
            if (state == BluetoothDevice.BOND_BONDING || !pairing.remove(device.address)) return
            val ok = if (state == BluetoothDevice.BOND_BONDED) 1 else 0
            runner.radioSend("bt bonded addr=${device.address} ok=$ok")
            return
        }
        val line = StringBuilder("bt found addr=").append(device.address)
        val name = intent.getStringExtra(BluetoothDevice.EXTRA_NAME) ?: runCatching { device.name }.getOrNull()
        if (!name.isNullOrEmpty()) line.append(" name=").append(encode(name))
        val cls = intent.getParcelableExtra<BluetoothClass>(BluetoothDevice.EXTRA_CLASS)
            ?: runCatching { device.bluetoothClass }.getOrNull()
        if (cls != null) line.append(" class=").append(cls.deviceClass)
        val rssi = intent.getShortExtra(BluetoothDevice.EXTRA_RSSI, Short.MIN_VALUE)
        if (rssi != Short.MIN_VALUE) line.append(" rssi=").append(rssi.toInt())
        runner.radioSend(line.toString())
    }

    private fun toast(id: Int) = Toast.makeText(context, id, Toast.LENGTH_LONG).show()

    companion object {
        /** 有藍牙操作在等權限時，畫面端讀這個欄位向使用者要。 */
        @Volatile
        var permissionWanted: HostLink? = null
            private set

        fun bluetoothPermissions(): Array<String> = if (Build.VERSION.SDK_INT >= 31) {
            arrayOf(Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT)
        } else {
            arrayOf(Manifest.permission.ACCESS_FINE_LOCATION)
        }

        fun encode(s: String): String = buildString {
            for (b in s.toByteArray(Charsets.UTF_8)) {
                val c = b.toInt() and 0xff
                if (c < 128 && (Character.isLetterOrDigit(c) || c.toChar() in ".:_-,")) append(c.toChar())
                else append('%').append("%02X".format(c))
            }
        }
    }
}
