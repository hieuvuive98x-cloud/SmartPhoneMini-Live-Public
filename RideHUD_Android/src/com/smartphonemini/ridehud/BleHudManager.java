package com.smartphonemini.ridehud;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;

import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.LinkedBlockingQueue;

/**
 * Real Native Android Bluetooth Low Energy (GATT) Client for SmartPhoneMini-HUD (ESP32-S3 NimBLE NUS).
 */
public class BleHudManager {
    public static final UUID SVC_UUID = UUID.fromString("6e400001-b5a3-f393-e0a9-e50e24dcca9e");
    public static final UUID RX_UUID  = UUID.fromString("6e400002-b5a3-f393-e0a9-e50e24dcca9e");

    public interface Listener {
        void onBleState(String state, String deviceName);
        void onBleDeviceFound(String name, String addr, int rssi);
        void onBleLog(String msg);
    }

    private final Context ctx;
    private final Listener listener;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final LinkedBlockingQueue<byte[]> txQueue = new LinkedBlockingQueue<>(128);
    private final Map<String, BluetoothDevice> foundMap = new LinkedHashMap<>();

    private BluetoothAdapter adapter;
    private BluetoothLeScanner scanner;
    private BluetoothGatt gatt;
    private BluetoothGattCharacteristic rxChar;
    private volatile boolean scanning = false;
    private volatile boolean connected = false;
    private volatile String connectedName = "";
    private volatile boolean writerRunning = false;

    public BleHudManager(Context context, Listener listener) {
        this.ctx = context.getApplicationContext();
        this.listener = listener;
        BluetoothManager bm = (BluetoothManager) ctx.getSystemService(Context.BLUETOOTH_SERVICE);
        if (bm != null) adapter = bm.getAdapter();
        startWriterThread();
    }

    public boolean isConnected() { return connected && rxChar != null; }
    public String getConnectedName() { return connectedName; }

    private void startWriterThread() {
        writerRunning = true;
        Thread t = new Thread(() -> {
            while (writerRunning) {
                try {
                    byte[] chunk = txQueue.take();
                    BluetoothGatt g = gatt;
                    BluetoothGattCharacteristic ch = rxChar;
                    if (g == null || ch == null || !connected) continue;
                    try {
                        if (Build.VERSION.SDK_INT >= 33) {
                            g.writeCharacteristic(ch, chunk, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
                        } else {
                            ch.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
                            ch.setValue(chunk);
                            g.writeCharacteristic(ch);
                        }
                        Thread.sleep(22);
                    } catch (SecurityException se) {
                        log("Thiếu quyền Bluetooth: " + se.getMessage());
                    } catch (Throwable ignored) {}
                } catch (InterruptedException ie) {
                    break;
                }
            }
        }, "BleTxWriter");
        t.setDaemon(true);
        t.start();
    }

    public void startScan(boolean autoConnectTarget) {
        if (adapter == null) {
            log("Thiết bị không có Bluetooth.");
            notifyState("err", "Không có BLE");
            return;
        }
        if (!adapter.isEnabled()) {
            log("Hãy bật Bluetooth trên điện thoại trước!");
            notifyState("err", "Bluetooth đang tắt");
            return;
        }
        stopScan();
        foundMap.clear();
        scanner = adapter.getBluetoothLeScanner();
        if (scanner == null) {
            log("Không khởi tạo được BLE Scanner.");
            return;
        }
        scanning = true;
        notifyState("scan", "Đang quét ESP32...");
        log("Bắt đầu quét BLE tìm SmartPhoneMini-HUD...");
        ScanSettings settings = new ScanSettings.Builder()
                .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                .build();
        try {
            scanner.startScan(null, settings, new ScanCallback() {
                @Override
                public void onScanResult(int callbackType, ScanResult result) {
                    handleScanResult(result, autoConnectTarget);
                }
                @Override
                public void onScanFailed(int errorCode) {
                    scanning = false;
                    log("Quét BLE lỗi mã: " + errorCode);
                    notifyState("err", "Lỗi quét BLE (" + errorCode + ")");
                }
            });
            mainHandler.postDelayed(() -> {
                if (scanning) {
                    stopScan();
                    if (!connected) {
                        log("Dừng quét (hết 12s). Mở app Bản đồ trên ESP32-S3 rồi quét lại.");
                        notifyState("off", "Chưa nối");
                    }
                }
            }, 12000);
        } catch (SecurityException se) {
            scanning = false;
            log("Chưa cấp quyền quét Bluetooth: " + se.getMessage());
            notifyState("err", "Thiếu quyền BLE");
        }
    }

    private ScanCallback activeScanCb;

    public void startScanSafe(boolean autoConnectTarget) {
        if (adapter == null || !adapter.isEnabled()) {
            log("Hãy bật Bluetooth trên điện thoại trước!");
            notifyState("err", "Bluetooth đang tắt");
            return;
        }
        stopScan();
        foundMap.clear();
        scanner = adapter.getBluetoothLeScanner();
        if (scanner == null) {
            log("Không lấy được BLE Scanner.");
            return;
        }
        scanning = true;
        notifyState("scan", "Đang quét ESP32...");
        log("Đang quét Bluetooth LE tìm SmartPhoneMini-HUD...");
        activeScanCb = new ScanCallback() {
            @Override
            public void onScanResult(int callbackType, ScanResult result) {
                handleScanResult(result, autoConnectTarget);
            }
            @Override
            public void onScanFailed(int errorCode) {
                scanning = false;
                log("Quét BLE lỗi: " + errorCode);
                notifyState("err", "Lỗi quét (" + errorCode + ")");
            }
        };
        try {
            ScanSettings settings = new ScanSettings.Builder()
                    .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                    .build();
            scanner.startScan(null, settings, activeScanCb);
            mainHandler.postDelayed(() -> {
                if (scanning) {
                    stopScan();
                    if (!connected) {
                        log("Hết thời gian quét 12s. Nếu ESP32 ở gần, hãy mở app Bản đồ trên ESP32 rồi bấm Quét lại.");
                        notifyState("off", "Chưa nối");
                    }
                }
            }, 12000);
        } catch (SecurityException se) {
            scanning = false;
            log("Thiếu quyền BLUETOOTH_SCAN: " + se.getMessage());
            notifyState("err", "Thiếu quyền BLE");
        }
    }

    private void handleScanResult(ScanResult r, boolean autoConnect) {
        if (r == null || r.getDevice() == null) return;
        BluetoothDevice dev = r.getDevice();
        String name = null;
        try { name = dev.getName(); } catch (SecurityException ignored) {}
        if ((name == null || name.isEmpty()) && r.getScanRecord() != null) {
            name = r.getScanRecord().getDeviceName();
        }
        boolean hasNus = r.getScanRecord() != null && r.getScanRecord().getServiceUuids() != null
                && r.getScanRecord().getServiceUuids().toString().toLowerCase().contains("6e400001");
        boolean isTarget = hasNus || (name != null && name.toLowerCase().contains("smartphonemini"));

        if (name != null && !name.isEmpty()) {
            String addr = dev.getAddress();
            if (!foundMap.containsKey(addr)) {
                foundMap.put(addr, dev);
                if (listener != null) listener.onBleDeviceFound(name, addr, r.getRssi());
            }
        }
        if (isTarget && autoConnect && !connected) {
            stopScan();
            log("Tìm thấy ESP32: " + (name != null ? name : dev.getAddress()) + " -> đang kết nối...");
            connectDevice(dev, name != null ? name : "SmartPhoneMini-HUD");
        }
    }

    public void stopScan() {
        if (scanning && scanner != null && activeScanCb != null) {
            try { scanner.stopScan(activeScanCb); } catch (Throwable ignored) {}
        }
        scanning = false;
        activeScanCb = null;
    }

    public void connectByAddress(String addr) {
        BluetoothDevice dev = foundMap.get(addr);
        if (dev == null && adapter != null) {
            try { dev = adapter.getRemoteDevice(addr); } catch (Throwable ignored) {}
        }
        if (dev != null) {
            stopScan();
            String nm = addr;
            try { if (dev.getName() != null) nm = dev.getName(); } catch (SecurityException ignored) {}
            connectDevice(dev, nm);
        }
    }

    private void connectDevice(BluetoothDevice dev, String displayName) {
        disconnect();
        notifyState("scan", "Đang nối " + displayName + "...");
        try {
            gatt = dev.connectGatt(ctx, false, new BluetoothGattCallback() {
                @Override
                public void onConnectionStateChange(BluetoothGatt g, int status, int newState) {
                    if (newState == BluetoothProfile.STATE_CONNECTED) {
                        connectedName = displayName;
                        log("BLE đã nối GATT với " + displayName + ", đang xin MTU 247...");
                        try {
                            if (!g.requestMtu(247)) g.discoverServices();
                        } catch (SecurityException se) {
                            log("Lỗi quyền BLE: " + se.getMessage());
                        }
                    } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                        connected = false;
                        rxChar = null;
                        txQueue.clear();
                        log("BLE đã ngắt kết nối (status=" + status + ")");
                        notifyState("off", "Đã ngắt");
                        try { g.close(); } catch (Throwable ignored) {}
                        if (gatt == g) gatt = null;
                    }
                }

                @Override
                public void onMtuChanged(BluetoothGatt g, int mtu, int status) {
                    log("BLE MTU = " + mtu + ", đang dò dịch vụ NUS...");
                    try { g.discoverServices(); } catch (SecurityException ignored) {}
                }

                @Override
                public void onServicesDiscovered(BluetoothGatt g, int status) {
                    BluetoothGattService svc = g.getService(SVC_UUID);
                    if (svc != null) {
                        rxChar = svc.getCharacteristic(RX_UUID);
                        if (rxChar != null) {
                            connected = true;
                            log("BLE SẴN SÀNG! Đã kết nối kênh NUS tới " + connectedName);
                            notifyState("ok", connectedName);
                            return;
                        }
                    }
                    log("Thiết bị này không có dịch vụ SmartPhoneMini-HUD (NUS).");
                    notifyState("err", "Sai thiết bị");
                    disconnect();
                }
            }, BluetoothDevice.TRANSPORT_LE);
        } catch (SecurityException se) {
            log("Chưa cấp quyền BLUETOOTH_CONNECT: " + se.getMessage());
            notifyState("err", "Thiếu quyền BLE");
        }
    }

    public void disconnect() {
        connected = false;
        rxChar = null;
        txQueue.clear();
        if (gatt != null) {
            try { gatt.disconnect(); } catch (Throwable ignored) {}
            try { gatt.close(); } catch (Throwable ignored) {}
            gatt = null;
        }
        notifyState("off", "Chưa nối");
    }

    public void sendJson(String json) {
        if (!isConnected() || json == null) return;
        byte[] all = (json + "\n").getBytes(StandardCharsets.UTF_8);
        int off = 0;
        while (off < all.length) {
            int n = Math.min(160, all.length - off);
            byte[] chunk = new byte[n];
            System.arraycopy(all, off, chunk, 0, n);
            if (!txQueue.offer(chunk)) {
                txQueue.poll();
                txQueue.offer(chunk);
            }
            off += n;
        }
    }

    public void shutdown() {
        writerRunning = false;
        stopScan();
        disconnect();
    }

    private void notifyState(String st, String name) {
        if (listener != null) mainHandler.post(() -> listener.onBleState(st, name));
    }
    private void log(String msg) {
        if (listener != null) mainHandler.post(() -> listener.onBleLog(msg));
    }
}
