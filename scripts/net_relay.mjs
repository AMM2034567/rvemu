#!/usr/bin/env node
/* Zero-dependency Node.js WebSocket <-> TCP/UDP relay for rvemu virtio-net.
 *
 * Usage:
 *   node scripts/net_relay.mjs
 *   node scripts/net_relay.mjs --port 8787 --host 127.0.0.1 --dns 223.5.5.5
 *
 * Then connect rvemu in the browser to ws://127.0.0.1:8787 (allowed even from https:// pages!).
 * Protocol matches web/net.js createSimpleWsTransport (binary frames):
 *   0x01 TCP_OPEN      [id:u32LE, port:u16LE, ip:4B] (client -> relay)
 *   0x02 TCP_CONNECTED [id:u32LE]                    (relay -> client)
 *   0x03 TCP_DATA      [id:u32LE, payload...]        (bidirectional)
 *   0x04 TCP_CLOSE     [id:u32LE, err:u8]            (bidirectional)
 *   0x05 UDP_DATA      [id:u32LE, port:u16LE, ip:4B, payload...] (bidirectional)
 */

import http from "node:http";
import crypto from "node:crypto";
import net from "node:net";
import dgram from "node:dgram";
import dns from "node:dns";

const MSG_TCP_OPEN = 0x01;
const MSG_TCP_CONNECTED = 0x02;
const MSG_TCP_DATA = 0x03;
const MSG_TCP_CLOSE = 0x04;
const MSG_UDP_DATA = 0x05;

const WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

// Parse CLI args
let host = "127.0.0.1";
let port = 8787;
let upstreamDns = "";
const args = process.argv.slice(2);
for (let i = 0; i < args.length; i++) {
  if (args[i] === "--host" && args[i + 1]) host = args[++i];
  else if (args[i] === "--port" && args[i + 1]) port = parseInt(args[++i], 10) || 8787;
  else if (args[i] === "--dns" && args[i + 1]) upstreamDns = args[++i];
  else if (args[i] === "--help" || args[i] === "-h") {
    console.log("Usage: node scripts/net_relay.mjs [--host 127.0.0.1] [--port 8787] [--dns <ipv4>]");
    process.exit(0);
  }
}
if (!upstreamDns) {
  const sys = dns.getServers().find((s) => /^\d+\.\d+\.\d+\.\d+$/.test(s));
  upstreamDns = sys || "1.1.1.1";
}

function encodeWsFrame(opcode, payload) {
  const len = payload.length;
  let hdr;
  if (len < 126) {
    hdr = Buffer.allocUnsafe(2);
    hdr[0] = 0x80 | opcode;
    hdr[1] = len;
  } else if (len < 65536) {
    hdr = Buffer.allocUnsafe(4);
    hdr[0] = 0x80 | opcode;
    hdr[1] = 126;
    hdr.writeUInt16BE(len, 2);
  } else {
    hdr = Buffer.allocUnsafe(10);
    hdr[0] = 0x80 | opcode;
    hdr[1] = 127;
    hdr.writeBigUInt64BE(BigInt(len), 2);
  }
  return Buffer.concat([hdr, payload]);
}

function handleWsClient(socket) {
  const tcpConns = new Map();
  const udpSockets = new Map(); // id -> { sock, timer }
  let closed = false;

  const sendBinary = (buf) => {
    if (!closed && !socket.destroyed) {
      socket.write(encodeWsFrame(0x02, buf));
    }
  };

  const closeUdpEntry = (id) => {
    const entry = udpSockets.get(id);
    if (!entry) return;
    udpSockets.delete(id);
    if (entry.timer) clearTimeout(entry.timer);
    try { entry.sock.close(); } catch {}
  };

  const cleanup = () => {
    if (closed) return;
    closed = true;
    for (const sock of tcpConns.values()) sock.destroy();
    tcpConns.clear();
    for (const id of Array.from(udpSockets.keys())) closeUdpEntry(id);
  };

  const handleRelayMsg = (buf) => {
    if (buf.length < 5) return;
    const type = buf[0];
    const id = buf.readUInt32LE(1);

    if (type === MSG_TCP_OPEN && buf.length >= 11) {
      const dstPort = buf.readUInt16LE(5);
      const dstIp = `${buf[7]}.${buf[8]}.${buf[9]}.${buf[10]}`;
      const sock = net.connect({ host: dstIp, port: dstPort });
      tcpConns.set(id, sock);

      let connected = false;
      sock.on("connect", () => {
        connected = true;
        const ok = Buffer.allocUnsafe(5);
        ok[0] = MSG_TCP_CONNECTED;
        ok.writeUInt32LE(id, 1);
        sendBinary(ok);
      });
      sock.on("data", (chunk) => {
        const out = Buffer.allocUnsafe(5 + chunk.length);
        out[0] = MSG_TCP_DATA;
        out.writeUInt32LE(id, 1);
        chunk.copy(out, 5);
        sendBinary(out);
      });
      sock.on("error", () => {
        if (!tcpConns.has(id)) return;
        tcpConns.delete(id);
        const cls = Buffer.allocUnsafe(6);
        cls[0] = MSG_TCP_CLOSE;
        cls.writeUInt32LE(id, 1);
        cls[5] = connected ? 0 : 1;
        sendBinary(cls);
      });
      sock.on("close", () => {
        if (!tcpConns.has(id)) return;
        tcpConns.delete(id);
        const cls = Buffer.allocUnsafe(6);
        cls[0] = MSG_TCP_CLOSE;
        cls.writeUInt32LE(id, 1);
        cls[5] = 0;
        sendBinary(cls);
      });
    } else if (type === MSG_TCP_DATA) {
      const sock = tcpConns.get(id);
      if (sock && !sock.destroyed && buf.length > 5) {
        sock.write(buf.subarray(5));
      }
    } else if (type === MSG_TCP_CLOSE) {
      const sock = tcpConns.get(id);
      if (sock) {
        tcpConns.delete(id);
        sock.destroy();
      }
    } else if (type === MSG_UDP_DATA && buf.length >= 11) {
      const dstPort = buf.readUInt16LE(5);
      let dstIp = `${buf[7]}.${buf[8]}.${buf[9]}.${buf[10]}`;
      // Redirect virtual DNS server 10.0.2.3:53 to configured upstream DNS
      if (dstIp === "10.0.2.3" && dstPort === 53) {
        dstIp = upstreamDns;
      }
      // Give each UDP request its own socket so concurrent A + AAAA DNS queries never collide
      closeUdpEntry(id);
      if (udpSockets.size >= 32) {
        closeUdpEntry(udpSockets.keys().next().value);
      }
      const uSock = dgram.createSocket("udp4");
      const timer = setTimeout(() => closeUdpEntry(id), 10000);
      udpSockets.set(id, { sock: uSock, timer });
      uSock.on("message", (msg, rinfo) => {
        const out = Buffer.allocUnsafe(11 + msg.length);
        out[0] = MSG_UDP_DATA;
        out.writeUInt32LE(id, 1);
        out.writeUInt16LE(rinfo.port, 5);
        const parts = rinfo.address.split(".").map((x) => parseInt(x, 10) & 0xff);
        out[7] = parts[0]; out[8] = parts[1]; out[9] = parts[2]; out[10] = parts[3];
        msg.copy(out, 11);
        sendBinary(out);
        closeUdpEntry(id);
      });
      uSock.on("error", () => closeUdpEntry(id));
      uSock.send(buf.subarray(11), dstPort, dstIp, (err) => {
        if (err) closeUdpEntry(id);
      });
    }
  };

  // Minimal RFC 6455 frame parser
  let rxBuf = Buffer.alloc(0);
  let fragOpcode = 0;
  let fragChunks = [];

  socket.on("data", (chunk) => {
    rxBuf = Buffer.concat([rxBuf, chunk]);
    while (rxBuf.length >= 2) {
      const b0 = rxBuf[0];
      const b1 = rxBuf[1];
      const fin = (b0 & 0x80) !== 0;
      const opcode = b0 & 0x0f;
      const masked = (b1 & 0x80) !== 0;
      let len = b1 & 0x7f;
      let off = 2;

      if (len === 126) {
        if (rxBuf.length < 4) return;
        len = rxBuf.readUInt16BE(2);
        off = 4;
      } else if (len === 127) {
        if (rxBuf.length < 10) return;
        len = Number(rxBuf.readBigUInt64BE(2));
        off = 10;
      }

      const maskLen = masked ? 4 : 0;
      if (rxBuf.length < off + maskLen + len) return;

      let mask = null;
      if (masked) {
        mask = rxBuf.subarray(off, off + 4);
        off += 4;
      }
      const payload = Buffer.from(rxBuf.subarray(off, off + len));
      rxBuf = rxBuf.subarray(off + len);

      if (mask) {
        for (let i = 0; i < payload.length; i++) payload[i] ^= mask[i & 3];
      }

      if (opcode === 0x08) { // Close
        if (!socket.destroyed) socket.end(encodeWsFrame(0x08, Buffer.alloc(0)));
        cleanup();
        return;
      }
      if (opcode === 0x09) { // Ping
        if (!socket.destroyed) socket.write(encodeWsFrame(0x0a, payload));
        continue;
      }
      if (opcode === 0x0a) continue; // Pong

      if (opcode === 0x02 || opcode === 0x00) {
        if (opcode === 0x02) {
          fragOpcode = 0x02;
          fragChunks = [payload];
        } else if (fragOpcode === 0x02) {
          fragChunks.push(payload);
        }
        if (fin && fragOpcode === 0x02) {
          const full = fragChunks.length === 1 ? fragChunks[0] : Buffer.concat(fragChunks);
          fragOpcode = 0;
          fragChunks = [];
          handleRelayMsg(full);
        }
      }
    }
  });

  socket.on("close", cleanup);
  socket.on("error", cleanup);
}

const server = http.createServer((_req, res) => {
  res.writeHead(200, { "Content-Type": "text/plain" });
  res.end("rvemu WebSocket net relay is running.\n");
});

server.on("upgrade", (req, socket) => {
  const key = req.headers["sec-websocket-key"];
  if (!key) {
    socket.destroy();
    return;
  }
  const accept = crypto.createHash("sha1").update(key + WS_GUID).digest("base64");
  socket.write(
    "HTTP/1.1 101 Switching Protocols\r\n" +
    "Upgrade: websocket\r\n" +
    "Connection: Upgrade\r\n" +
    `Sec-WebSocket-Accept: ${accept}\r\n\r\n`
  );
  console.log(`[relay] client connected (${req.socket.remoteAddress})`);
  handleWsClient(socket);
});

server.listen(port, host, () => {
  console.log(`[relay] listening on ws://${host}:${port} (upstream DNS: ${upstreamDns})`);
});
