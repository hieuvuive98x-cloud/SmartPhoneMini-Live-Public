package com.smartphonemini.ridehud;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.BatteryManager;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Persistent Foreground Service running REAL Android GPS + BLE GATT + Simulator WS + OSRM Routing.
 */
public class RideNavService extends Service implements LocationListener {
    private static final String CH_ID = "ridehud_nav";
    private static final int NOTIF_ID = 1001;

    public interface UiCallback {
        void onStateJson(String json);
        void onPlacesJson(String json);
        void onBleDevice(String name, String addr, int rssi);
        void onLog(String msg);
    }

    public class LocalBinder extends Binder {
        public RideNavService getService() { return RideNavService.this; }
    }

    private final IBinder binder = new LocalBinder();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());

    private BleHudManager ble;
    private SimWsClient sim;
    private LocationManager locMgr;
    private UiCallback uiCb;

    // Live Telemetry State
    private volatile boolean gpsActive = false;
    private volatile boolean simDriving = false;
    private volatile boolean hasGps = false;
    private volatile double lat = 0, lon = 0;
    private volatile int speedKmh = 0, speedLimit = 50, headingDeg = 0, accuracyM = 0, turnCode = 0;
    private volatile String roadName = "", cityName = "", navText = "", navDist = "", routeSummary = "";
    private volatile String bleState = "off", bleName = "Chưa nối";
    private volatile boolean simConnected = false;
    private volatile String simLabel = "Chưa nối";
    private volatile long lastRevMs = 0;

    private final List<double[]> fullRoutePts = new ArrayList<>(); // 100% diem goc OSRM
    private final List<double[]> routePts = new ArrayList<>();     // toi da 5000 diem uu tien quanh xe gui sang ESP32
    private final List<double[]> trailPts = new ArrayList<>();
    private final List<RouteStep> routeSteps = new ArrayList<>();
    private int stepIdx = 0;
    private int simIdx = 0;
    private int lastWindowIdx = 0;
    private volatile double activeDestLat = 0, activeDestLon = 0;
    private volatile String activeDestName = "";
    private volatile boolean hasActiveDest = false;
    private volatile long lastRerouteMs = 0;
    private volatile boolean rerouting = false;

    private static class RouteStep {
        double lat, lon;
        int code;
        String text, road;
    }

    private final Runnable sendLoop = new Runnable() {
        @Override
        public void run() {
            if (simDriving && !routePts.isEmpty()) {
                stepSimDrive();
            }
            if (hasGps) {
                updateRouteProgress();
                maybeUpdateDynamicRoute();
                maybeReverseGeocode();
                transmitTelemetry();
            }
            pushUiState();
            mainHandler.postDelayed(this, 1000);
        }
    };

    @Override
    public void onCreate() {
        super.onCreate();
        locMgr = (LocationManager) getSystemService(LOCATION_SERVICE);
        ble = new BleHudManager(this, new BleHudManager.Listener() {
            @Override
            public void onBleState(String state, String deviceName) {
                bleState = state;
                bleName = deviceName;
                if ("ok".equals(state) && !routePts.isEmpty()) {
                    sendRouteChunksAsync();
                }
                pushUiState();
            }
            @Override
            public void onBleDeviceFound(String name, String addr, int rssi) {
                if (uiCb != null) uiCb.onBleDevice(name, addr, rssi);
            }
            @Override
            public void onBleLog(String msg) { emitLog("[BLE] " + msg); }
        });

        sim = new SimWsClient(new SimWsClient.Listener() {
            @Override
            public void onSimState(boolean connected, String label) {
                simConnected = connected;
                simLabel = label;
                if (connected && !routePts.isEmpty()) {
                    sendRouteChunksAsync();
                }
                pushUiState();
            }
            @Override
            public void onSimLog(String msg) { emitLog("[SIM] " + msg); }
        });

        // Do NOT call startForeground(LOCATION) before ACCESS_FINE_LOCATION is granted (Android 14+ rule).
        // Foreground mode activates automatically inside startGps() once permission is granted!
        mainHandler.post(sendLoop);
    }

    private void startForegroundSafe() {
        NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (nm != null && Build.VERSION.SDK_INT >= 26) {
            NotificationChannel ch = new NotificationChannel(CH_ID, "RideHUD GPS & BLE", NotificationManager.IMPORTANCE_LOW);
            nm.createNotificationChannel(ch);
        }
        Intent openIntent = new Intent(this, MainActivity.class);
        PendingIntent pi = PendingIntent.getActivity(this, 0, openIntent,
                PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        Notification notif = new Notification.Builder(this, CH_ID)
                .setContentTitle("SmartPhoneMini RideHUD")
                .setContentText("Đang sẵn sàng chia sẻ GPS & điều khiển Bản đồ")
                .setSmallIcon(android.R.drawable.ic_menu_mylocation)
                .setContentIntent(pi)
                .setOngoing(true)
                .build();
        try {
            if (Build.VERSION.SDK_INT >= 29) {
                startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_LOCATION);
            } else {
                startForeground(NOTIF_ID, notif);
            }
        } catch (Throwable ignored) {}
    }

    @Override
    public IBinder onBind(Intent intent) { return binder; }

    @Override
    public void onDestroy() {
        mainHandler.removeCallbacks(sendLoop);
        stopGps();
        if (ble != null) ble.shutdown();
        if (sim != null) sim.disconnect();
        super.onDestroy();
    }

    public void setUiCallback(UiCallback cb) {
        this.uiCb = cb;
        pushUiState();
    }

    // ==================== BLE & SIM CONTROLS ====================
    public void bleScan() { ble.startScanSafe(true); }
    public void bleConnect(String addr) { ble.connectByAddress(addr); }
    public void bleDisconnect() { ble.disconnect(); }
    public void simConnect(String hostPort) { sim.connect(hostPort); }
    public void simDisconnect() { sim.disconnect(); }

    public void setSpeedLimit(int lim) {
        speedLimit = Math.max(0, Math.min(200, lim));
        transmitTelemetry();
        pushUiState();
    }

    public void sendRemoteCmd(String cmdName) {
        String payload = "{\"cmd\":\"" + cmdName + "\"}";
        sendBoth(payload);
        emitLog("Đã gửi lệnh điều khiển ESP32: " + cmdName);
    }

    public void clearRouteAndTrail() {
        simDriving = false;
        hasActiveDest = false;
        synchronized (fullRoutePts) { fullRoutePts.clear(); }
        synchronized (routePts) { routePts.clear(); }
        synchronized (trailPts) { trailPts.clear(); }
        synchronized (routeSteps) { routeSteps.clear(); }
        stepIdx = 0; lastWindowIdx = 0; navText = ""; navDist = ""; turnCode = 0; routeSummary = "";
        sendBoth("{\"rt_clr\":1,\"tr_clr\":1,\"nav\":\"\",\"dist\":\"\"}");
        emitLog("Đã xóa tuyến đường & vết hành trình trên ESP32.");
        pushUiState();
    }

    // ==================== REAL ANDROID GPS ====================
    public void startGps() {
        simDriving = false;
        if (locMgr == null) { emitLog("Thiết bị không có LocationManager."); return; }
        try {
            locMgr.removeUpdates(this);
            boolean any = false;
            if (locMgr.isProviderEnabled(LocationManager.GPS_PROVIDER)) {
                locMgr.requestLocationUpdates(LocationManager.GPS_PROVIDER, 1000, 1.0f, this, Looper.getMainLooper());
                Location last = locMgr.getLastKnownLocation(LocationManager.GPS_PROVIDER);
                if (last != null) onLocationChanged(last);
                any = true;
            }
            if (locMgr.isProviderEnabled(LocationManager.NETWORK_PROVIDER)) {
                locMgr.requestLocationUpdates(LocationManager.NETWORK_PROVIDER, 2000, 5.0f, this, Looper.getMainLooper());
                Location last = locMgr.getLastKnownLocation(LocationManager.NETWORK_PROVIDER);
                if (last != null && !hasGps) onLocationChanged(last);
                any = true;
            }
            gpsActive = any;
            if (any) startForegroundSafe();
            emitLog(any ? "Đã bật GPS Android thực tế!" : "Hãy bật Vị trí (GPS) trong cài đặt điện thoại!");
        } catch (SecurityException se) {
            gpsActive = false;
            emitLog("Chưa cấp quyền Vị trí GPS: " + se.getMessage());
        }
        pushUiState();
    }

    public void stopGps() {
        gpsActive = false;
        if (locMgr != null) {
            try { locMgr.removeUpdates(this); } catch (Throwable ignored) {}
        }
        pushUiState();
    }

    @Override
    public void onLocationChanged(Location loc) {
        if (loc == null || simDriving) return;
        double la = loc.getLatitude(), lo = loc.getLongitude();
        if (hasGps && haversineM(lat, lon, la, lo) > 4.0) {
            headingDeg = loc.hasBearing() ? Math.round(loc.getBearing()) : (int) Math.round(bearingDeg(lat, lon, la, lo));
        } else if (loc.hasBearing()) {
            headingDeg = Math.round(loc.getBearing());
        }
        lat = la; lon = lo;
        speedKmh = loc.hasSpeed() ? Math.round(loc.getSpeed() * 3.6f) : 0;
        accuracyM = loc.hasAccuracy() ? Math.round(loc.getAccuracy()) : 0;
        hasGps = true;
        pushTrailPoint(la, lo);
        transmitTelemetry();
        pushUiState();
    }

    @Override public void onStatusChanged(String provider, int status, Bundle extras) {}
    @Override public void onProviderEnabled(String provider) {}
    @Override public void onProviderDisabled(String provider) {}

    // ==================== PLACE SEARCH & OSRM ROUTING ====================
    public void searchPlaces(String query) {
        if (query == null || query.trim().isEmpty()) return;
        final String q = query.trim();
        new Thread(() -> {
            try {
                emitLog("Đang tìm địa điểm: " + q);
                StringBuilder u = new StringBuilder("https://photon.komoot.io/api/?limit=5&q=")
                        .append(URLEncoder.encode(q, "UTF-8"));
                if (hasGps) {
                    u.append(String.format(Locale.US, "&lat=%.5f&lon=%.5f", lat, lon));
                }
                String resp = httpGet(u.toString());
                JSONArray out = new JSONArray();
                if (resp != null) {
                    JSONArray feats = new JSONObject(resp).optJSONArray("features");
                    if (feats != null) {
                        for (int i = 0; i < feats.length(); i++) {
                            JSONObject f = feats.getJSONObject(i);
                            JSONArray c = f.getJSONObject("geometry").getJSONArray("coordinates");
                            JSONObject p = f.getJSONObject("properties");
                            String name = firstNonEmpty(p.optString("name"), p.optString("street"), p.optString("district"), q);
                            String sub = joinNonEmpty(", ", p.optString("street"), p.optString("district"), p.optString("city"), p.optString("state"));
                            JSONObject item = new JSONObject();
                            item.put("name", name);
                            item.put("sub", sub);
                            item.put("lat", c.getDouble(1));
                            item.put("lon", c.getDouble(0));
                            out.put(item);
                        }
                    }
                }
                if (out.length() == 0) {
                    emitLog("Không tìm thấy địa điểm nào cho: " + q);
                } else {
                    emitLog("Tìm thấy " + out.length() + " kết quả. Chọn điểm đến để tính đường!");
                }
                final String json = out.toString();
                mainHandler.post(() -> { if (uiCb != null) uiCb.onPlacesJson(json); });
            } catch (Throwable e) {
                emitLog("Lỗi tìm địa điểm: " + e.getMessage());
            }
        }, "PlaceSearch").start();
    }

    public void routeTo(double destLat, double destLon, String destName) {
        if (!hasGps) {
            emitLog("Chưa có vị trí GPS hiện tại! Hãy bấm 'Bật GPS thực tế' trước.");
            return;
        }
        activeDestLat = destLat;
        activeDestLon = destLon;
        activeDestName = destName != null ? destName : "Điểm đến";
        hasActiveDest = true;
        rerouting = true;
        new Thread(() -> {
            try {
                emitLog("Đang tính tuyến đường OSRM tới " + activeDestName + "...");
                String url = String.format(Locale.US,
                        "https://router.project-osrm.org/route/v1/driving/%.6f,%.6f;%.6f,%.6f?steps=true&overview=full&geometries=geojson",
                        lon, lat, destLon, destLat);
                String resp = httpGet(url);
                if (resp == null) { emitLog("Không kết nối được máy chủ OSRM."); return; }
                JSONObject root = new JSONObject(resp);
                JSONArray routes = root.optJSONArray("routes");
                if (routes == null || routes.length() == 0) { emitLog("Không tìm thấy đường đi."); return; }
                JSONObject rt = routes.getJSONObject(0);
                JSONArray coords = rt.getJSONObject("geometry").getJSONArray("coordinates");
                List<double[]> raw = new ArrayList<>(coords.length());
                for (int i = 0; i < coords.length(); i++) {
                    JSONArray pt = coords.getJSONArray(i);
                    raw.add(new double[]{ pt.getDouble(1), pt.getDouble(0) });
                }
                synchronized (fullRoutePts) {
                    fullRoutePts.clear();
                    fullRoutePts.addAll(raw);
                }
                lastWindowIdx = 0;
                List<double[]> prioritized = buildPriorityRoute(raw, lat, lon, 5000);
                synchronized (routePts) {
                    routePts.clear();
                    routePts.addAll(prioritized);
                }

                List<RouteStep> steps = new ArrayList<>();
                JSONArray legs = rt.optJSONArray("legs");
                if (legs != null) {
                    for (int li = 0; li < legs.length(); li++) {
                        JSONArray stArr = legs.getJSONObject(li).optJSONArray("steps");
                        if (stArr == null) continue;
                        for (int si = 0; si < stArr.length(); si++) {
                            JSONObject st = stArr.getJSONObject(si);
                            JSONObject m = st.getJSONObject("maneuver");
                            JSONArray loc = m.getJSONArray("location");
                            String type = m.optString("type", "");
                            String mod = m.optString("modifier", "");
                            String stName = st.optString("name", "");
                            RouteStep rs = new RouteStep();
                            rs.lat = loc.getDouble(1);
                            rs.lon = loc.getDouble(0);
                            rs.road = stName;
                            int[] mc = mapManeuver(type, mod);
                            rs.code = mc[0];
                            String dir = maneuverText(rs.code);
                            rs.text = stName.isEmpty() ? dir : (dir + " " + stName);
                            steps.add(rs);
                        }
                    }
                }
                synchronized (routeSteps) {
                    routeSteps.clear();
                    routeSteps.addAll(steps);
                }
                stepIdx = 0;
                double km = rt.optDouble("distance", 0) / 1000.0;
                int mins = Math.max(1, (int) Math.round(rt.optDouble("duration", 0) / 60.0));
                routeSummary = String.format(Locale.US, "🏁 %s · %.1f km (~%d phút) · %d điểm", activeDestName, km, mins, prioritized.size());
                updateRouteProgress();
                sendRouteChunksSync();
                transmitTelemetry();
                emitLog("Đã gửi trọn tuyến đường chuẩn (" + prioritized.size() + "/" + raw.size() + " điểm, " + String.format(Locale.US, "%.1f km", km) + ") sang ESP32!");
                mainHandler.post(this::pushUiState);
            } catch (Throwable e) {
                emitLog("Lỗi tính đường: " + e.getMessage());
            } finally {
                rerouting = false;
            }
        }, "OsrmRoute").start();
    }

    // Vua di vua tu cap nhat tuyen:
    // 1. Neu tuyen > 5000 diem: tu truot cua so 5000 diem uu tien gan vi tri dang dung
    // 2. Neu di lech khoi tuyen > 140m (re nham hem/duong khac): tu tinh lai lo trinh OSRM moi!
    private void maybeUpdateDynamicRoute() {
        if (!hasGps || rerouting) return;
        List<double[]> fullCopy;
        synchronized (fullRoutePts) {
            if (fullRoutePts.size() < 2) return;
            fullCopy = new ArrayList<>(fullRoutePts);
        }
        int nearIdx = 0;
        double minD = Double.MAX_VALUE;
        for (int i = 0; i < fullCopy.size(); i++) {
            double d = haversineM(lat, lon, fullCopy.get(i)[0], fullCopy.get(i)[1]);
            if (d < minD) { minD = d; nearIdx = i; }
        }
        // 1. Tu dong truot cua so chi tiet 5000 diem khi chay sau vao tuyen sieu dai (>5000 diem)
        if (fullCopy.size() > 5000 && Math.abs(nearIdx - lastWindowIdx) >= 1500) {
            lastWindowIdx = nearIdx;
            List<double[]> updated = buildPriorityRoute(fullCopy, lat, lon, 5000);
            synchronized (routePts) {
                routePts.clear();
                routePts.addAll(updated);
            }
            emitLog("Đang trượt cửa sổ tuyến đường chuẩn 5000 điểm quanh vị trí xe...");
            sendRouteChunksAsync();
            return;
        }
        // 2. Tu dong tinh lai tuyen neu di lech > 140m (chi khi dung GPS that, gian cach 12s)
        long now = System.currentTimeMillis();
        if (!simDriving && hasActiveDest && minD > 140.0 && (now - lastRerouteMs > 12000)) {
            lastRerouteMs = now;
            emitLog("Phát hiện lệch tuyến (" + Math.round(minD) + "m) → tự cập nhật lộ trình mới!");
            routeTo(activeDestLat, activeDestLon, activeDestName);
        }
    }

    public void toggleSimDrive() {
        if (simDriving) {
            simDriving = false;
            emitLog("Đã dừng chạy thử lộ trình.");
            pushUiState();
            return;
        }
        synchronized (routePts) {
            if (routePts.size() < 2) {
                emitLog("Hãy tìm một điểm đến trước để chạy thử dọc đường!");
                return;
            }
        }
        simIdx = 0;
        synchronized (trailPts) { trailPts.clear(); }
        simDriving = true;
        emitLog("Bắt đầu chạy thử dọc lộ trình thực tế!");
        pushUiState();
    }

    private void stepSimDrive() {
        double[] cur, nxt;
        synchronized (routePts) {
            if (routePts.isEmpty()) { simDriving = false; return; }
            if (simIdx >= routePts.size()) simIdx = 0;
            cur = routePts.get(simIdx);
            nxt = routePts.get(Math.min(simIdx + 1, routePts.size() - 1));
            simIdx++;
        }
        if (cur != nxt) headingDeg = (int) Math.round(bearingDeg(cur[0], cur[1], nxt[0], nxt[1]));
        lat = cur[0]; lon = cur[1]; speedKmh = 38 + (simIdx % 12); accuracyM = 4; hasGps = true;
        pushTrailPoint(lat, lon);
    }

    // ==================== HELPERS ====================
    private void sendRouteChunksAsync() {
        new Thread(this::sendRouteChunksSync, "RouteSend").start();
    }

    private void sendRouteChunksSync() {
        List<double[]> copy;
        synchronized (routePts) { copy = new ArrayList<>(routePts); }
        if (copy.isEmpty()) return;
        // Over BLE (MTU 247): 6 pts/packet (~140 bytes); over Simulator WS: 24 pts/packet (instant!)
        boolean useBle = (ble != null && ble.isConnected());
        int chunk = useBle ? 6 : 50;
        int delayMs = useBle ? 12 : 4;
        for (int i = 0; i < copy.size(); i += chunk) {
            try {
                JSONArray arr = new JSONArray();
                for (int j = i; j < Math.min(i + chunk, copy.size()); j++) {
                    JSONArray p = new JSONArray();
                    p.put(Math.round(copy.get(j)[0] * 1000000.0) / 1000000.0);
                    p.put(Math.round(copy.get(j)[1] * 1000000.0) / 1000000.0);
                    arr.put(p);
                }
                JSONObject o = new JSONObject();
                if (i == 0) { o.put("rt_rst", 1); o.put("rt", arr); }
                else { o.put("rt_add", arr); }
                sendBoth(o.toString());
                Thread.sleep(delayMs);
            } catch (Throwable ignored) {}
        }
    }

    private void transmitTelemetry() {
        if (!hasGps) return;
        try {
            JSONObject o = new JSONObject();
            o.put("lat", Math.round(lat * 100000.0) / 100000.0);
            o.put("lon", Math.round(lon * 100000.0) / 100000.0);
            o.put("spd", speedKmh);
            o.put("hdg", headingDeg);
            o.put("lim", speedLimit);
            o.put("t", turnCode);
            if (!roadName.isEmpty()) o.put("rd", trunc(roadName, 42));
            else if (!cityName.isEmpty()) o.put("rd", trunc(cityName, 42));
            if (!cityName.isEmpty()) o.put("city", trunc(cityName, 42));
            if (!navText.isEmpty()) o.put("nav", trunc(navText, 56));
            if (!navDist.isEmpty()) o.put("dist", trunc(navDist, 18));
            int bat = getBatteryPct();
            if (bat >= 0) o.put("bat", bat);
            sendBoth(o.toString());
        } catch (Throwable ignored) {}
    }

    private void sendBoth(String json) {
        if (ble != null && ble.isConnected()) ble.sendJson(json);
        if (sim != null && sim.isConnected()) sim.sendBleJson(json);
    }

    private void updateRouteProgress() {
        synchronized (routeSteps) {
            if (routeSteps.isEmpty() || !hasGps) return;
            while (stepIdx < routeSteps.size() - 1) {
                RouteStep s = routeSteps.get(stepIdx);
                if (haversineM(lat, lon, s.lat, s.lon) < 28.0) stepIdx++;
                else break;
            }
            RouteStep cur = routeSteps.get(stepIdx);
            double d = haversineM(lat, lon, cur.lat, cur.lon);
            turnCode = cur.code;
            navText = cur.text;
            navDist = d >= 1000 ? String.format(Locale.US, "%.1fkm", d / 1000.0) : (Math.round(d) + "m");
            if (cur.road != null && !cur.road.isEmpty()) roadName = cur.road;
        }
    }

    private void maybeReverseGeocode() {
        long now = System.currentTimeMillis();
        if (!hasGps || now - lastRevMs < 15000) return;
        lastRevMs = now;
        final double la = lat, lo = lon;
        new Thread(() -> {
            try {
                String resp = httpGet(String.format(Locale.US, "https://photon.komoot.io/reverse?lat=%.5f&lon=%.5f", la, lo));
                if (resp == null) return;
                JSONArray feats = new JSONObject(resp).optJSONArray("features");
                if (feats == null || feats.length() == 0) return;
                JSONObject p = feats.getJSONObject(0).getJSONObject("properties");
                String rd = firstNonEmpty(p.optString("street"), p.optString("name"), p.optString("district"), "");
                String ct = firstNonEmpty(p.optString("city"), p.optString("district"), p.optString("county"), p.optString("state"));
                if (!rd.isEmpty() && routeSteps.isEmpty()) roadName = rd;
                if (!ct.isEmpty()) cityName = ct;
                mainHandler.post(this::pushUiState);
            } catch (Throwable ignored) {}
        }, "RevGeo").start();
    }

    private void pushTrailPoint(double la, double lo) {
        synchronized (trailPts) {
            if (!trailPts.isEmpty()) {
                double[] last = trailPts.get(trailPts.size() - 1);
                double d = haversineM(last[0], last[1], la, lo);
                if (d < 12.0) return;
                if (d > 500.0) trailPts.clear();
            }
            trailPts.add(new double[]{la, lo});
            if (trailPts.size() > 128) trailPts.remove(0);
        }
    }

    private void pushUiState() {
        if (uiCb == null) return;
        try {
            JSONObject o = new JSONObject();
            o.put("bleState", bleState);
            o.put("bleName", bleName);
            o.put("simConnected", simConnected);
            o.put("simLabel", simLabel);
            o.put("gpsActive", gpsActive);
            o.put("simDriving", simDriving);
            o.put("hasGps", hasGps);
            o.put("lat", lat);
            o.put("lon", lon);
            o.put("spd", speedKmh);
            o.put("hdg", headingDeg);
            o.put("acc", accuracyM);
            o.put("lim", speedLimit);
            o.put("road", roadName);
            o.put("city", cityName);
            o.put("nav", navText);
            o.put("dist", navDist);
            o.put("summary", routeSummary);
            JSONArray ra = new JSONArray();
            synchronized (routePts) {
                // Chi rut gon ban ve truoc tren dien thoai <= 260 diem cho UI nhe, con ESP32 nhan du 5000 diem!
                int step = routePts.size() > 260 ? (routePts.size() / 260) : 1;
                for (int i = 0; i < routePts.size(); i += step) {
                    double[] p = routePts.get(i);
                    JSONArray a = new JSONArray(); a.put(p[0]); a.put(p[1]); ra.put(a);
                }
                if (routePts.size() > 1) {
                    double[] last = routePts.get(routePts.size() - 1);
                    JSONArray a = new JSONArray(); a.put(last[0]); a.put(last[1]); ra.put(a);
                }
            }
            JSONArray ta = new JSONArray();
            synchronized (trailPts) {
                for (double[] p : trailPts) { JSONArray a = new JSONArray(); a.put(p[0]); a.put(p[1]); ta.put(a); }
            }
            o.put("route", ra);
            o.put("trail", ta);
            uiCb.onStateJson(o.toString());
        } catch (Throwable ignored) {}
    }

    private void emitLog(String msg) {
        mainHandler.post(() -> { if (uiCb != null) uiCb.onLog(msg); });
    }

    private int getBatteryPct() {
        try {
            BatteryManager bm = (BatteryManager) getSystemService(BATTERY_SERVICE);
            if (bm != null) return bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY);
        } catch (Throwable ignored) {}
        return -1;
    }

    private static String httpGet(String urlStr) throws Exception {
        HttpURLConnection c = (HttpURLConnection) new URL(urlStr).openConnection();
        c.setRequestProperty("User-Agent", "SmartPhoneMini-RideHUD/1.0 (Android)");
        c.setConnectTimeout(7000);
        c.setReadTimeout(7000);
        if (c.getResponseCode() != 200) { c.disconnect(); return null; }
        BufferedReader br = new BufferedReader(new InputStreamReader(c.getInputStream(), StandardCharsets.UTF_8));
        StringBuilder sb = new StringBuilder();
        String line;
        while ((line = br.readLine()) != null) sb.append(line);
        br.close();
        c.disconnect();
        return sb.toString();
    }

    private static double haversineM(double la1, double lo1, double la2, double lo2) {
        double R = 6371000.0, dLa = Math.toRadians(la2 - la1), dLo = Math.toRadians(lo2 - lo1);
        double a = Math.sin(dLa/2)*Math.sin(dLa/2) + Math.cos(Math.toRadians(la1))*Math.cos(Math.toRadians(la2))*Math.sin(dLo/2)*Math.sin(dLo/2);
        return 2 * R * Math.atan2(Math.sqrt(a), Math.sqrt(1 - a));
    }

    private static double bearingDeg(double la1, double lo1, double la2, double lo2) {
        double rLa1 = Math.toRadians(la1), rLa2 = Math.toRadians(la2), dLo = Math.toRadians(lo2 - lo1);
        double y = Math.sin(dLo) * Math.cos(rLa2);
        double x = Math.cos(rLa1) * Math.sin(rLa2) - Math.sin(rLa1) * Math.cos(rLa2) * Math.cos(dLo);
        return (Math.toDegrees(Math.atan2(y, x)) + 360.0) % 360.0;
    }

    // Uu tien ve 100% diem chi tiet quanh vi tri dang dung (len toi 5000 diem);
    // neu tuyen sieu dai > 5000 diem -> giu 4850 diem chi tiet ngay truoc mat + ~150 moc thang toi dich!
    private static List<double[]> buildPriorityRoute(List<double[]> full, double curLat, double curLon, int maxN) {
        if (full.size() <= maxN) return new ArrayList<>(full);
        int nearIdx = 0;
        double minD = Double.MAX_VALUE;
        for (int i = 0; i < full.size(); i++) {
            double d = haversineM(curLat, curLon, full.get(i)[0], full.get(i)[1]);
            if (d < minD) { minD = d; nearIdx = i; }
        }
        int startIdx = Math.max(0, nearIdx - 40);
        int tailQuota = 150;
        int detailBudget = maxN - tailQuota;
        int detailEnd = Math.min(full.size(), startIdx + detailBudget);

        List<double[]> out = new ArrayList<>(maxN);
        for (int i = startIdx; i < detailEnd; i++) {
            out.add(full.get(i));
        }
        // Doan cuoi xa tít -> noi moc thang gian luoc toi dich
        int rem = full.size() - detailEnd;
        if (rem > 0) {
            int take = Math.min(tailQuota, rem);
            for (int k = 1; k <= take; k++) {
                int idx = detailEnd + (int) Math.round((double) k * (rem - 1) / (double) take);
                if (idx >= full.size()) idx = full.size() - 1;
                out.add(full.get(idx));
            }
        }
        return out;
    }

    private static int[] mapManeuver(String type, String mod) {
        if ("arrive".equals(type)) return new int[]{5};
        if (mod == null || mod.isEmpty()) return new int[]{1};
        if (mod.contains("right")) return new int[]{2};
        if (mod.contains("left")) return new int[]{3};
        if (mod.contains("uturn")) return new int[]{4};
        return new int[]{1};
    }

    private static String maneuverText(int c) {
        switch (c) {
            case 2: return "Rẽ phải";
            case 3: return "Rẽ trái";
            case 4: return "Quay đầu";
            case 5: return "Đến nơi";
            default: return "Đi thẳng";
        }
    }

    private static String firstNonEmpty(String... xs) {
        for (String s : xs) if (s != null && !s.trim().isEmpty()) return s.trim();
        return "";
    }

    private static String joinNonEmpty(String sep, String... xs) {
        StringBuilder sb = new StringBuilder();
        for (String s : xs) {
            if (s != null && !s.trim().isEmpty()) {
                if (sb.length() > 0) sb.append(sep);
                sb.append(s.trim());
            }
        }
        return sb.toString();
    }

    private static String trunc(String s, int max) {
        return s.length() <= max ? s : s.substring(0, max);
    }
}
