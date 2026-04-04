'use strict';

const http = require('http');
const { WebSocketServer } = require('ws');
const { exec, execSync } = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');
const crypto = require('crypto');

// --- Configuration ---
const PORT = parseInt(process.env.PORT || '3000', 10);
const PIN = process.env.REMOTE_PIN || crypto.randomInt(100000, 999999).toString();
const FRAME_INTERVAL_MS = 100; // ~10fps; screencapture is slow, adjust as needed
const TEMP_FRAME = path.join(os.tmpdir(), 'remote_desktop_frame.jpg');
const CLIPBOARD_POLL_MS = 500;

// --- Key name mapping (Windows KeyboardEvent.key → robotjs) ---
const KEY_MAP = {
  'Enter': 'enter',
  'Backspace': 'backspace',
  'Delete': 'delete',
  'Tab': 'tab',
  'Escape': 'escape',
  ' ': 'space',
  'ArrowUp': 'up',
  'ArrowDown': 'down',
  'ArrowLeft': 'left',
  'ArrowRight': 'right',
  'Home': 'home',
  'End': 'end',
  'PageUp': 'pageup',
  'PageDown': 'pagedown',
  'Insert': 'insert',
  'Shift': 'shift',
  'Control': 'control',
  'Alt': 'alt',
  'Meta': 'command',
  'CapsLock': 'caps_lock',
  'F1': 'f1', 'F2': 'f2', 'F3': 'f3', 'F4': 'f4',
  'F5': 'f5', 'F6': 'f6', 'F7': 'f7', 'F8': 'f8',
  'F9': 'f9', 'F10': 'f10', 'F11': 'f11', 'F12': 'f12',
};

function mapKey(winKey) {
  if (KEY_MAP[winKey]) return KEY_MAP[winKey];
  // Single printable character
  if (winKey.length === 1) return winKey.toLowerCase();
  return null;
}

// --- robotjs setup ---
let robot;
let screenWidth = 1920;
let screenHeight = 1080;

try {
  robot = require('robotjs');
  const size = robot.getScreenSize();
  screenWidth = size.width;
  screenHeight = size.height;
  console.log(`[INFO] robotjs loaded. Screen: ${screenWidth}x${screenHeight}`);
} catch (e) {
  console.warn('[WARN] robotjs not available. Mouse/keyboard injection disabled.');
  console.warn('       Run: npm install  (requires Xcode CLT on macOS)');
  robot = null;
}

// --- Screen capture ---
function captureFrame() {
  return new Promise((resolve, reject) => {
    exec(`screencapture -t jpg -x "${TEMP_FRAME}"`, (err) => {
      if (err) return reject(err);
      fs.readFile(TEMP_FRAME, (readErr, data) => {
        if (readErr) return reject(readErr);
        resolve(data);
      });
    });
  });
}

// --- Clipboard helpers ---
function getMacClipboard() {
  try {
    return execSync('pbpaste', { encoding: 'utf8', timeout: 1000 });
  } catch {
    return '';
  }
}

function setMacClipboard(text) {
  try {
    // Sanitize: escape single quotes for shell
    const escaped = text.replace(/'/g, "'\\''");
    execSync(`printf '%s' '${escaped}' | pbcopy`, { timeout: 1000 });
  } catch (e) {
    console.warn('[WARN] pbcopy failed:', e.message);
  }
}

// --- HTTP server (just for status page) ---
const httpServer = http.createServer((req, res) => {
  if (req.url === '/' || req.url === '/status') {
    const connected = activeClient !== null;
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    res.end(`<!DOCTYPE html>
<html>
<head><meta charset="utf-8"><title>Remote Desktop Server</title></head>
<body style="font-family:sans-serif;padding:2em">
<h2>Remote Desktop Server</h2>
<p>Status: <strong>${connected ? '🟢 Client connected' : '🔴 Waiting for client'}</strong></p>
<p>PIN: <strong style="font-size:2em;letter-spacing:0.2em">${PIN}</strong></p>
<p>Port: ${PORT}</p>
<p>Screen: ${screenWidth} x ${screenHeight}</p>
<p style="color:#888;font-size:0.9em">Open this page on the Mac to check server status.<br>
On Windows, run remote_desktop.exe and enter this Mac's IP address and PIN.</p>
</body>
</html>`);
  } else {
    res.writeHead(404);
    res.end('Not found');
  }
});

// --- WebSocket server ---
const wss = new WebSocketServer({ server: httpServer, path: '/ws' });

let activeClient = null;
let captureTimer = null;
let clipboardTimer = null;
let lastClipboardText = getMacClipboard();

function startCapture(ws) {
  let capturing = false;

  captureTimer = setInterval(async () => {
    if (capturing || ws.readyState !== ws.OPEN) return;
    capturing = true;
    try {
      const jpegData = await captureFrame();
      if (ws.readyState === ws.OPEN) {
        ws.send(jpegData);
      }
    } catch (e) {
      console.error('[ERROR] captureFrame:', e.message);
    } finally {
      capturing = false;
    }
  }, FRAME_INTERVAL_MS);
}

function startClipboardSync(ws) {
  clipboardTimer = setInterval(() => {
    if (ws.readyState !== ws.OPEN) return;
    try {
      const current = getMacClipboard();
      if (current !== lastClipboardText) {
        lastClipboardText = current;
        const msg = JSON.stringify({ type: 'clipboard', text: current });
        ws.send(msg);
      }
    } catch (e) {
      // ignore
    }
  }, CLIPBOARD_POLL_MS);
}

function stopTimers() {
  if (captureTimer) { clearInterval(captureTimer); captureTimer = null; }
  if (clipboardTimer) { clearInterval(clipboardTimer); clipboardTimer = null; }
}

wss.on('connection', (ws, req) => {
  const remoteAddr = req.socket.remoteAddress;
  console.log(`[INFO] New connection from ${remoteAddr}`);

  // Only allow one client at a time
  if (activeClient !== null) {
    console.log('[INFO] Rejecting: another client already connected');
    ws.close(4000, 'Already connected');
    return;
  }

  let authenticated = false;

  // Send screen size info
  ws.send(JSON.stringify({
    type: 'screen_size',
    width: screenWidth,
    height: screenHeight,
  }));

  ws.on('message', (data, isBinary) => {
    if (isBinary) return; // Only expect text from client

    let msg;
    try {
      msg = JSON.parse(data.toString('utf8'));
    } catch {
      return;
    }

    // --- Authentication ---
    if (!authenticated) {
      if (msg.type === 'auth' && msg.pin === PIN) {
        authenticated = true;
        activeClient = ws;
        ws.send(JSON.stringify({ type: 'auth_ok' }));
        console.log(`[INFO] Client authenticated from ${remoteAddr}`);
        startCapture(ws);
        startClipboardSync(ws);
      } else {
        ws.send(JSON.stringify({ type: 'auth_fail' }));
        ws.close(4001, 'Invalid PIN');
        console.log(`[WARN] Auth failed from ${remoteAddr}`);
      }
      return;
    }

    // --- Input events ---
    if (robot) {
      try {
        handleInputEvent(msg);
      } catch (e) {
        console.error('[ERROR] Input event:', e.message);
      }
    }

    // --- Clipboard from client ---
    if (msg.type === 'clipboard' && typeof msg.text === 'string') {
      lastClipboardText = msg.text; // suppress echo
      setMacClipboard(msg.text);
    }
  });

  ws.on('close', (code, reason) => {
    console.log(`[INFO] Client disconnected (${code})`);
    if (activeClient === ws) {
      activeClient = null;
      stopTimers();
    }
  });

  ws.on('error', (err) => {
    console.error('[ERROR] WebSocket:', err.message);
    if (activeClient === ws) {
      activeClient = null;
      stopTimers();
    }
  });
});

function handleInputEvent(msg) {
  if (!robot) return;

  switch (msg.type) {
    case 'mousemove': {
      const x = Math.round(msg.x * screenWidth);
      const y = Math.round(msg.y * screenHeight);
      robot.moveMouse(x, y);
      break;
    }
    case 'mousedown': {
      const btn = msg.button === 'right' ? 'right' : 'left';
      robot.mouseToggle('down', btn);
      break;
    }
    case 'mouseup': {
      const btn = msg.button === 'right' ? 'right' : 'left';
      robot.mouseToggle('up', btn);
      break;
    }
    case 'scroll': {
      const dx = Math.round(msg.dx || 0);
      const dy = Math.round(msg.dy || 0);
      robot.scrollMouse(dx, dy);
      break;
    }
    case 'keydown': {
      const key = mapKey(msg.key);
      if (key) robot.keyToggle(key, 'down');
      break;
    }
    case 'keyup': {
      const key = mapKey(msg.key);
      if (key) robot.keyToggle(key, 'up');
      break;
    }
    default:
      break;
  }
}

// --- Start server ---
httpServer.listen(PORT, '0.0.0.0', () => {
  const ifaces = os.networkInterfaces();
  const addresses = [];
  for (const name of Object.keys(ifaces)) {
    for (const iface of ifaces[name]) {
      if (iface.family === 'IPv4' && !iface.internal) {
        addresses.push(iface.address);
      }
    }
  }

  console.log('');
  console.log('╔══════════════════════════════════════════╗');
  console.log('║       Remote Desktop Server (Mac)        ║');
  console.log('╠══════════════════════════════════════════╣');
  console.log(`║  PIN:  ${PIN.padEnd(34)}║`);
  console.log(`║  Port: ${String(PORT).padEnd(34)}║`);
  for (const addr of addresses) {
    console.log(`║  IP:   ${addr.padEnd(34)}║`);
  }
  console.log('╠══════════════════════════════════════════╣');
  console.log('║  macOS required permissions:             ║');
  console.log('║  - Accessibility (for input injection)   ║');
  console.log('║  - Screen Recording (for screencapture)  ║');
  console.log('╚══════════════════════════════════════════╝');
  console.log('');
  console.log('Waiting for Windows client connection...');
  console.log(`Status page: http://localhost:${PORT}/`);
  console.log('');
});
