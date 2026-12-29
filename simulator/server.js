#!/usr/bin/env node
// SmartPhoneMini-Live — Native C + LVGL v9.6.1 Simulator Bridge Server (Zero external dependencies)
// Spawns build/spm_sim, streams real 240x320 / 320x240 RGB565 LVGL frames over WebSocket to Chrome (:8765),
// and bridges Chrome real touch/swipe, 16kHz Mic, 24kHz Speaker, Geolocation, and Gemini Live 1/4 WS.

const http = require('http');
const net = require('net');
const crypto = require('crypto');
const fs = require('fs');
const path = require('path');
const os = require('os');
const { spawn, execSync } = require('child_process');

const PORT = Number(process.env.PORT || 8765);
const SIM_TCP_PORT = 18765;
const SIM_DIR = __dirname;
const REPO_DIR = path.resolve(SIM_DIR, '..');
const BIN_PATH = path.join(SIM_DIR, 'build', 'spm_sim');

function extractApiKey() {
  try {
    const src = fs.readFileSync(path.join(REPO_DIR, 'main', 'sys', 'gemini_live.c'), 'utf8');
    const m = src.match(/#define\s+GLIVE_DEFAULT_API_KEY\s+"([^"]+)"/);
    return m ? m[1] : '';
  } catch { return ''; }
}

function getLocalIp() {
  const ifaces = os.networkInterfaces();
  for (const name of Object.keys(ifaces)) {
    for (const n of ifaces[name] || []) {
      if (n.family === 'IPv4' && !n.internal) return n.address;
    }
  }
  return '127.0.0.1';
}

// ==================== NATIVE C BINARY PROCESS MANAGER ====================
let simProc = null;
let simSock = null;
let lastFrameBuf = null;
const wsClients = new Set();

function startSimBinary() {
  if (simProc) { try { simProc.kill('SIGKILL'); } catch {} simProc = null; }
  if (simSock) { try { simSock.destroy(); } catch {} simSock = null; }
  lastFrameBuf = null;
  try { execSync('pkill -9 -f spm_sim_bin || true', { stdio: 'ignore' }); } catch {}
  // Android /storage/emulated/0 is mounted noexec -> copy binary to executable $TMPDIR
  const execBin = path.join(process.env.TMPDIR || '/data/user/0/ai.antigem/files/usr/tmp', 'spm_sim_bin');
  try { fs.unlinkSync(execBin); } catch {}
  fs.copyFileSync(BIN_PATH, execBin);
  fs.chmodSync(execBin, 0o755);
  simProc = spawn(execBin, [], { cwd: SIM_DIR, stdio: ['ignore', 'pipe', 'pipe'] });
  simProc.stderr.on('data', (d) => {
    const lines = d.toString().split(/\r?\n/).filter(Boolean);
    for (const l of lines) {
      broadcastText(JSON.stringify({ type: 'log', line: l }));
    }
  });
  simProc.on('exit', (code) => {
    console.log('spm_sim exited:', code);
    simProc = null;
  });
  setTimeout(connectSimTcp, 350);
}

function sendToSim(obj) {
  if (simSock && !simSock.destroyed) {
    try { simSock.write(JSON.stringify(obj) + '\n'); } catch {}
  }
}

function connectSimTcp() {
  if (simSock) { try { simSock.destroy(); } catch {} simSock = null; }
  const sock = net.createConnection({ host: '127.0.0.1', port: SIM_TCP_PORT });
  simSock = sock;
  let rx = Buffer.alloc(0);

  sock.on('connect', () => {
    console.log('Connected to native spm_sim LVGL TCP stream');
    sendToSim({ t: 'refresh' });
  });

  sock.on('data', (chunk) => {
    rx = Buffer.concat([rx, chunk]);
    while (rx.length >= 8) {
      const magic = rx.toString('ascii', 0, 4);
      if (magic === 'FRM1') {
        if (rx.length < 12) break;
        const w = rx.readUInt16LE(4);
        const h = rx.readUInt16LE(6);
        const total = 12 + w * h * 2;
        if (rx.length < total) break;
        const pkt = Buffer.from(rx.subarray(0, total));
        rx = rx.subarray(total);
        lastFrameBuf = pkt;
        broadcastBinary(pkt);
      } else if (magic === 'EVT1') {
        const len = rx.readUInt32LE(4);
        if (rx.length < 8 + len) break;
        const json = rx.toString('utf8', 8, 8 + len);
        rx = rx.subarray(8 + len);
        broadcastText(json);
      } else {
        // Resync
        rx = rx.subarray(1);
      }
    }
  });

  sock.on('error', () => {
    setTimeout(() => { if (simProc) connectSimTcp(); }, 600);
  });
  sock.on('close', () => {
    if (simSock === sock) simSock = null;
  });
}

// ==================== MINIMAL RFC6455 WEBSOCKET SERVER ====================
function wsSendFrame(socket, opcode, payloadBuf) {
  if (socket.destroyed) return;
  const len = payloadBuf.length;
  let hdr;
  if (len < 126) {
    hdr = Buffer.from([0x80 | opcode, len]);
  } else if (len < 65536) {
    hdr = Buffer.alloc(4);
    hdr[0] = 0x80 | opcode; hdr[1] = 126; hdr.writeUInt16BE(len, 2);
  } else {
    hdr = Buffer.alloc(10);
    hdr[0] = 0x80 | opcode; hdr[1] = 127;
    hdr.writeUInt32BE(0, 2); hdr.writeUInt32BE(len, 6);
  }
  try { socket.write(Buffer.concat([hdr, payloadBuf])); } catch {}
}

function broadcastBinary(buf) {
  for (const s of wsClients) wsSendFrame(s, 0x2, buf);
}
function broadcastText(str) {
  const b = Buffer.from(str, 'utf8');
  for (const s of wsClients) wsSendFrame(s, 0x1, b);
}

function attachWsClient(socket) {
  wsClients.add(socket);
  if (lastFrameBuf) wsSendFrame(socket, 0x2, lastFrameBuf);
  sendToSim({ t: 'refresh' });

  let buf = Buffer.alloc(0);
  socket.on('data', (chunk) => {
    buf = Buffer.concat([buf, chunk]);
    while (buf.length >= 2) {
      const opcode = buf[0] & 0x0f;
      const masked = (buf[1] & 0x80) !== 0;
      let plen = buf[1] & 0x7f;
      let off = 2;
      if (plen === 126) { if (buf.length < 4) return; plen = buf.readUInt16BE(2); off = 4; }
      else if (plen === 127) { if (buf.length < 10) return; plen = buf.readUInt32BE(6); off = 10; }
      const mlen = masked ? 4 : 0;
      if (buf.length < off + mlen + plen) return;
      let payload = Buffer.from(buf.subarray(off + mlen, off + mlen + plen));
      if (masked) {
        const mask = buf.subarray(off, off + 4);
        for (let i = 0; i < payload.length; i++) payload[i] ^= mask[i & 3];
      }
      buf = buf.subarray(off + mlen + plen);

      if (opcode === 0x8) { socket.end(); return; }
      if (opcode === 0x9) { wsSendFrame(socket, 0xA, payload); continue; }
      if (opcode === 0x1) {
        try { sendToSim(JSON.parse(payload.toString('utf8'))); } catch {}
      }
    }
  });
  socket.on('close', () => wsClients.delete(socket));
  socket.on('error', () => wsClients.delete(socket));
}

// ==================== HTTP SERVER ====================
const server = http.createServer((req, res) => {
  res.setHeader('Access-Control-Allow-Origin', '*');
  const u = new URL(req.url, `http://127.0.0.1:${PORT}`);

  if (u.pathname === '/' || u.pathname === '/index.html') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-store' });
    return res.end(fs.readFileSync(path.join(SIM_DIR, 'index.html')));
  }

  // Serve RideHUD Companion GPS & Route App at /ride and /RideHUD_App/*
  if (u.pathname === '/ride' || u.pathname === '/RideHUD_App' || u.pathname === '/RideHUD_App/' || u.pathname === '/RideHUD_App/index.html') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-store' });
    return res.end(fs.readFileSync(path.join(SIM_DIR, '..', 'RideHUD_App', 'index.html')));
  }
  if (u.pathname === '/RideHUD_App/manifest.json') {
    res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8' });
    return res.end(fs.readFileSync(path.join(SIM_DIR, '..', 'RideHUD_App', 'manifest.json')));
  }

  if (u.pathname === '/api/info') {
    res.writeHead(200, { 'Content-Type': 'application/json' });
    return res.end(JSON.stringify({
      ok: true,
      mode: 'native-lvgl-9.6.1',
      project: 'SmartPhoneMini-Live',
      ip: getLocalIp(),
      port: PORT,
      sim_running: Boolean(simProc),
      sim_connected: Boolean(simSock && !simSock.destroyed),
      has_frame: Boolean(lastFrameBuf),
      api_key: extractApiKey(),
    }));
  }

  if (u.pathname === '/api/frame.raw') {
    if (!lastFrameBuf) { res.writeHead(503); return res.end('No frame yet'); }
    res.writeHead(200, { 'Content-Type': 'application/octet-stream' });
    return res.end(lastFrameBuf);
  }

  if (u.pathname === '/api/restart' && req.method === 'POST') {
    startSimBinary();
    res.writeHead(200, { 'Content-Type': 'application/json' });
    return res.end(JSON.stringify({ ok: true }));
  }

  res.writeHead(404);
  res.end('Not Found');
});

server.on('upgrade', (req, socket) => {
  if (req.url !== '/ws') { socket.destroy(); return; }
  const key = req.headers['sec-websocket-key'];
  const accept = crypto.createHash('sha1').update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
  socket.write(
    'HTTP/1.1 101 Switching Protocols\r\n' +
    'Upgrade: websocket\r\n' +
    'Connection: Upgrade\r\n' +
    `Sec-WebSocket-Accept: ${accept}\r\n\r\n`
  );
  attachWsClient(socket);
});

server.listen(PORT, '0.0.0.0', () => {
  console.log(`SmartPhoneMini-Live NATIVE LVGL Simulator: http://localhost:${PORT}`);
  startSimBinary();
});

process.on('SIGINT', () => { if (simProc) simProc.kill('SIGKILL'); process.exit(0); });
process.on('SIGTERM', () => { if (simProc) simProc.kill('SIGKILL'); process.exit(0); });
