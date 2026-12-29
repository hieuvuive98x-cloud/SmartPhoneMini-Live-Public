package com.smartphonemini.ridehud;

import android.Manifest;
import android.annotation.SuppressLint;
import android.app.Activity;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.os.IBinder;
import android.view.Window;
import android.view.WindowManager;
import android.webkit.JavascriptInterface;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;

public class MainActivity extends Activity {
    private static final int REQ_PERMS = 42;

    private WebView webView;
    private RideNavService svc;
    private boolean bound = false;

    private final ServiceConnection conn = new ServiceConnection() {
        @Override
        public void onServiceConnected(ComponentName name, IBinder binder) {
            svc = ((RideNavService.LocalBinder) binder).getService();
            bound = true;
            svc.setUiCallback(new RideNavService.UiCallback() {
                @Override
                public void onStateJson(String json) {
                    callJs("window.onNativeState && window.onNativeState(" + JSONObject.quote(json) + ")");
                }
                @Override
                public void onPlacesJson(String json) {
                    callJs("window.onNativePlaces && window.onNativePlaces(" + JSONObject.quote(json) + ")");
                }
                @Override
                public void onBleDevice(String name, String addr, int rssi) {
                    callJs("window.onNativeBleDevice && window.onNativeBleDevice(" +
                            JSONObject.quote(name) + "," + JSONObject.quote(addr) + "," + rssi + ")");
                }
                @Override
                public void onLog(String msg) {
                    callJs("window.onNativeLog && window.onNativeLog(" + JSONObject.quote(msg) + ")");
                }
            });
            // Auto-start GPS if permission already granted
            if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED) {
                svc.startGps();
            }
        }

        @Override
        public void onServiceDisconnected(ComponentName name) {
            bound = false;
            svc = null;
        }
    };

    @SuppressLint("SetJavaScriptEnabled")
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 21) {
            getWindow().setStatusBarColor(0xFF07101F);
            getWindow().setNavigationBarColor(0xFF07101F);
        }

        webView = new WebView(this);
        webView.setBackgroundColor(0xFF07101F);
        WebSettings ws = webView.getSettings();
        ws.setJavaScriptEnabled(true);
        ws.setDomStorageEnabled(true);
        ws.setAllowFileAccess(true);
        webView.setWebViewClient(new WebViewClient());
        webView.addJavascriptInterface(new Bridge(), "AndroidBridge");
        setContentView(webView);
        webView.loadUrl("file:///android_asset/ui.html");

        requestNeededPermissions();

        Intent svcIntent = new Intent(this, RideNavService.class);
        startService(svcIntent);
        bindService(svcIntent, conn, Context.BIND_AUTO_CREATE);
    }

    private void requestNeededPermissions() {
        List<String> list = new ArrayList<>();
        String[] base = new String[]{
                Manifest.permission.ACCESS_FINE_LOCATION,
                Manifest.permission.ACCESS_COARSE_LOCATION
        };
        for (String p : base) {
            if (checkSelfPermission(p) != PackageManager.PERMISSION_GRANTED) list.add(p);
        }
        if (Build.VERSION.SDK_INT >= 31) {
            String[] ble = new String[]{
                    Manifest.permission.BLUETOOTH_SCAN,
                    Manifest.permission.BLUETOOTH_CONNECT
            };
            for (String p : ble) {
                if (checkSelfPermission(p) != PackageManager.PERMISSION_GRANTED) list.add(p);
            }
        }
        if (Build.VERSION.SDK_INT >= 33) {
            if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
                list.add(Manifest.permission.POST_NOTIFICATIONS);
            }
        }
        if (!list.isEmpty()) {
            requestPermissions(list.toArray(new String[0]), REQ_PERMS);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQ_PERMS && svc != null) {
            if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED) {
                svc.startGps();
            }
        }
    }

    @Override
    protected void onDestroy() {
        if (bound) {
            if (svc != null) svc.setUiCallback(null);
            unbindService(conn);
            bound = false;
        }
        super.onDestroy();
    }

    private void callJs(String script) {
        runOnUiThread(() -> {
            if (webView != null) webView.evaluateJavascript(script, null);
        });
    }

    public class Bridge {
        @JavascriptInterface public void requestPerms() { runOnUiThread(MainActivity.this::requestNeededPermissions); }
        @JavascriptInterface public void bleScan() { if (svc != null) svc.bleScan(); }
        @JavascriptInterface public void bleConnect(String addr) { if (svc != null) svc.bleConnect(addr); }
        @JavascriptInterface public void bleDisconnect() { if (svc != null) svc.bleDisconnect(); }
        @JavascriptInterface public void simConnect(String hp) { if (svc != null) svc.simConnect(hp); }
        @JavascriptInterface public void simDisconnect() { if (svc != null) svc.simDisconnect(); }
        @JavascriptInterface public void startGps() { if (svc != null) runOnUiThread(() -> svc.startGps()); }
        @JavascriptInterface public void stopGps() { if (svc != null) runOnUiThread(() -> svc.stopGps()); }
        @JavascriptInterface public void searchPlaces(String q) { if (svc != null) svc.searchPlaces(q); }
        @JavascriptInterface public void routeTo(double la, double lo, String nm) { if (svc != null) svc.routeTo(la, lo, nm); }
        @JavascriptInterface public void toggleSimDrive() { if (svc != null) svc.toggleSimDrive(); }
        @JavascriptInterface public void clearRoute() { if (svc != null) svc.clearRouteAndTrail(); }
        @JavascriptInterface public void setLimit(int lim) { if (svc != null) svc.setSpeedLimit(lim); }
        @JavascriptInterface public void sendCmd(String cmd) { if (svc != null) svc.sendRemoteCmd(cmd); }
    }
}
