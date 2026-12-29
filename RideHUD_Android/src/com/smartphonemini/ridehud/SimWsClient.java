package com.smartphonemini.ridehud;

import android.os.Handler;
import android.os.Looper;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.Base64;
import java.util.concurrent.LinkedBlockingQueue;

/**
 * Lightweight zero-dependency RFC6455 WebSocket Client to link directly with
 * SmartPhoneMini-Live Native LVGL Simulator (ws://127.0.0.1:8765/ws or LAN IP).
 */
public class SimWsClient {
    public interface Listener {
        void onSimState(boolean connected, String label);
        void onSimLog(String msg);
    }

    private final Listener listener;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final LinkedBlockingQueue<String> txQueue = new LinkedBlockingQueue<>(128);
    private final SecureRandom rng = new SecureRandom();

    private volatile Socket sock;
    private volatile OutputStream out;
    private volatile boolean connected = false;
    private volatile String currentTarget = "127.0.0.1:8765";

    public SimWsClient(Listener listener) {
        this.listener = listener;
        Thread writer = new Thread(() -> {
            while (true) {
                try {
                    String text = txQueue.take();
                    if (!connected || out == null) continue;
                    synchronized (this) {
                        if (connected && out != null) {
                            writeTextFrame(out, text);
                        }
                    }
                } catch (InterruptedException ie) {
                    break;
                } catch (Throwable e) {
                    closeInternal("Mất kết nối giả lập: " + e.getMessage());
                }
            }
        }, "SimWsTx");
        writer.setDaemon(true);
        writer.start();
    }

    public boolean isConnected() { return connected; }
    public String getTarget() { return currentTarget; }

    public void connect(String hostPort) {
        disconnect();
        if (hostPort == null || hostPort.trim().isEmpty()) hostPort = "127.0.0.1:8765";
        String clean = hostPort.trim().replace("http://", "").replace("https://", "").replace("ws://", "").replace("/ws", "");
        String host = clean;
        int port = 8765;
        int colon = clean.lastIndexOf(':');
        if (colon > 0) {
            host = clean.substring(0, colon);
            try { port = Integer.parseInt(clean.substring(colon + 1)); } catch (Exception ignored) {}
        }
        final String fHost = host;
        final int fPort = port;
        currentTarget = fHost + ":" + fPort;

        Thread t = new Thread(() -> {
            try {
                log("Đang kết nối giả lập " + fHost + ":" + fPort + "...");
                Socket s = new Socket();
                s.connect(new InetSocketAddress(fHost, fPort), 4000);
                s.setTcpNoDelay(true);
                OutputStream os = s.getOutputStream();
                InputStream is = new BufferedInputStream(s.getInputStream());

                byte[] keyBytes = new byte[16];
                rng.nextBytes(keyBytes);
                String wsKey = Base64.getEncoder().encodeToString(keyBytes);
                String req = "GET /ws HTTP/1.1\r\n" +
                        "Host: " + fHost + ":" + fPort + "\r\n" +
                        "Upgrade: websocket\r\n" +
                        "Connection: Upgrade\r\n" +
                        "Sec-WebSocket-Key: " + wsKey + "\r\n" +
                        "Sec-WebSocket-Version: 13\r\n\r\n";
                os.write(req.getBytes(StandardCharsets.US_ASCII));
                os.flush();

                // Read HTTP response headers until \r\n\r\n
                ByteArrayOutputStream hdr = new ByteArrayOutputStream();
                int prev = 0, b;
                while ((b = is.read()) != -1) {
                    hdr.write(b);
                    int sz = hdr.size();
                    if (sz >= 4) {
                        byte[] arr = hdr.toByteArray();
                        if (arr[sz-4]=='\r' && arr[sz-3]=='\n' && arr[sz-2]=='\r' && arr[sz-1]=='\n') break;
                    }
                    if (sz > 4096) break;
                }
                String resp = hdr.toString("US-ASCII");
                if (!resp.contains("101")) {
                    s.close();
                    closeInternal("Giả lập từ chối WS: " + resp.split("\r\n")[0]);
                    return;
                }

                sock = s;
                out = os;
                connected = true;
                notifyState(true, fHost + ":" + fPort);
                log("ĐÃ KẾT NỐI trình giả lập " + fHost + ":" + fPort + "!");

                // Drain incoming frames (LVGL RGB565 frames / pings) so socket buffer never blocks
                byte[] skipBuf = new byte[8192];
                while (connected && !s.isClosed()) {
                    int b0 = is.read();
                    if (b0 < 0) break;
                    int b1 = is.read();
                    if (b1 < 0) break;
                    int opcode = b0 & 0x0F;
                    long len = b1 & 0x7F;
                    if (len == 126) {
                        int h = is.read(), l = is.read();
                        if (h < 0 || l < 0) break;
                        len = ((h & 0xFF) << 8) | (l & 0xFF);
                    } else if (len == 127) {
                        len = 0;
                        for (int i = 0; i < 8; i++) {
                            int x = is.read();
                            if (x < 0) { len = -1; break; }
                            len = (len << 8) | (x & 0xFF);
                        }
                        if (len < 0) break;
                    }
                    long rem = len;
                    while (rem > 0) {
                        int n = is.read(skipBuf, 0, (int) Math.min(skipBuf.length, rem));
                        if (n <= 0) { rem = -1; break; }
                        rem -= n;
                    }
                    if (rem < 0 || opcode == 8) break;
                }
                closeInternal("Giả lập đã đóng kết nối.");
            } catch (Throwable e) {
                closeInternal("Không nối được giả lập (" + e.getMessage() + ")");
            }
        }, "SimWsRx");
        t.setDaemon(true);
        t.start();
    }

    public void sendBleJson(String innerJson) {
        if (!connected || innerJson == null) return;
        String escaped = innerJson.replace("\\", "\\\\").replace("\"", "\\\"");
        String envelope = "{\"t\":\"ble_rx\",\"json\":\"" + escaped + "\"}";
        if (!txQueue.offer(envelope)) {
            txQueue.poll();
            txQueue.offer(envelope);
        }
    }

    public void disconnect() {
        closeInternal(null);
    }

    private void closeInternal(String reason) {
        boolean was = connected;
        connected = false;
        txQueue.clear();
        Socket s = sock;
        sock = null;
        out = null;
        if (s != null) {
            try { s.close(); } catch (Throwable ignored) {}
        }
        if (was || reason != null) {
            notifyState(false, "Chưa nối");
            if (reason != null) log(reason);
        }
    }

    private void writeTextFrame(OutputStream os, String text) throws Exception {
        byte[] payload = text.getBytes(StandardCharsets.UTF_8);
        byte[] mask = new byte[4];
        rng.nextBytes(mask);
        ByteArrayOutputStream frame = new ByteArrayOutputStream(payload.length + 14);
        frame.write(0x81); // FIN + TEXT
        if (payload.length < 126) {
            frame.write(0x80 | payload.length);
        } else if (payload.length < 65536) {
            frame.write(0x80 | 126);
            frame.write((payload.length >> 8) & 0xFF);
            frame.write(payload.length & 0xFF);
        } else {
            frame.write(0x80 | 127);
            for (int i = 7; i >= 0; i--) frame.write((int)((((long)payload.length) >> (i * 8)) & 0xFF));
        }
        frame.write(mask);
        for (int i = 0; i < payload.length; i++) {
            frame.write(payload[i] ^ mask[i & 3]);
        }
        os.write(frame.toByteArray());
        os.flush();
    }

    private void notifyState(boolean ok, String lbl) {
        if (listener != null) mainHandler.post(() -> listener.onSimState(ok, lbl));
    }
    private void log(String msg) {
        if (listener != null) mainHandler.post(() -> listener.onSimLog(msg));
    }
}
