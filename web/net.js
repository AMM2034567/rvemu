/* Pure-JS virtual Ethernet router & user-space TCP/IP stack for virtio-net.
 *
 * Provides offline ARP, DHCP (10.0.2.15/24), ICMP echo (10.0.2.2), and full
 * concurrent TCP/UDP forwarding through a pluggable Transport Adapter.
 *
 * Default adapter: createSimpleWsTransport (compact binary multiplexing over WebSocket,
 * matching scripts/net_relay.mjs).
 * Extension seam: pass any custom transport implementing the same interface (e.g., Wisp).
 */

(function (globalScope) {
  const GUEST_MAC = new Uint8Array([0x52, 0x54, 0x00, 0x12, 0x34, 0x56]);
  const GW_MAC    = new Uint8Array([0x52, 0x54, 0x00, 0x12, 0x34, 0x01]);
  const GUEST_IP  = new Uint8Array([10, 0, 2, 15]);
  const GW_IP     = new Uint8Array([10, 0, 2, 2]);
  const DNS_IP    = new Uint8Array([10, 0, 2, 3]);
  const NETMASK   = new Uint8Array([255, 255, 255, 0]);

  const ETH_ARP   = 0x0806;
  const ETH_IPV4  = 0x0800;
  const IP_ICMP   = 1;
  const IP_TCP    = 6;
  const IP_UDP    = 17;

  const TCP_FIN   = 0x01;
  const TCP_SYN   = 0x02;
  const TCP_RST   = 0x04;
  const TCP_PSH   = 0x08;
  const TCP_ACK   = 0x10;
  const TCP_MSS   = 1400;

  /* Simple binary WebSocket relay frame types (matches scripts/net_relay.mjs) */
  const MSG_TCP_OPEN      = 0x01;
  const MSG_TCP_CONNECTED = 0x02;
  const MSG_TCP_DATA      = 0x03;
  const MSG_TCP_CLOSE     = 0x04;
  const MSG_UDP_DATA      = 0x05;

  function rd16(b, o) { return (b[o] << 8) | b[o + 1]; }
  function wr16(b, o, v) { b[o] = (v >>> 8) & 0xff; b[o + 1] = v & 0xff; }
  function rd32(b, o) { return ((b[o] << 24) | (b[o + 1] << 16) | (b[o + 2] << 8) | b[o + 3]) >>> 0; }
  function wr32(b, o, v) {
    b[o] = (v >>> 24) & 0xff; b[o + 1] = (v >>> 16) & 0xff;
    b[o + 2] = (v >>> 8) & 0xff; b[o + 3] = v & 0xff;
  }
  function wr32le(b, o, v) {
    b[o] = v & 0xff; b[o + 1] = (v >>> 8) & 0xff;
    b[o + 2] = (v >>> 16) & 0xff; b[o + 3] = (v >>> 24) & 0xff;
  }
  function rd32le(b, o) {
    return (b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)) >>> 0;
  }
  function wr16le(b, o, v) { b[o] = v & 0xff; b[o + 1] = (v >>> 8) & 0xff; }
  function rd16le(b, o) { return b[o] | (b[o + 1] << 8); }

  function eqBytes(a, ao, b, bo, n) {
    for (let i = 0; i < n; i++) if (a[ao + i] !== b[bo + i]) return false;
    return true;
  }

  function ipToStr(b, o = 0) {
    return `${b[o]}.${b[o + 1]}.${b[o + 2]}.${b[o + 3]}`;
  }

  function inetChecksum(buf, off, len, pseudoSum = 0) {
    let sum = pseudoSum;
    let i = off;
    const end = off + len;
    while (i + 1 < end) {
      sum += (buf[i] << 8) | buf[i + 1];
      i += 2;
    }
    if (i < end) sum += buf[i] << 8;
    while (sum > 0xffff) sum = (sum & 0xffff) + (sum >>> 16);
    return (~sum) & 0xffff;
  }

  function tcpPseudoSum(srcIp, dstIp, proto, l4Len) {
    return (
      ((srcIp[0] << 8) | srcIp[1]) +
      ((srcIp[2] << 8) | srcIp[3]) +
      ((dstIp[0] << 8) | dstIp[1]) +
      ((dstIp[2] << 8) | dstIp[3]) +
      proto +
      l4Len
    );
  }

  /* --- Default Transport Adapter: Simple binary WebSocket relay --- */
  function createSimpleWsTransport(hooks = {}) {
    let ws = null;
    let state = "off"; // off | connecting | connected | error

    function setState(next, detail = "") {
      state = next;
      if (hooks.onStatusChange) hooks.onStatusChange(next, detail);
    }

    function sendBin(u8) {
      if (ws && ws.readyState === 1) {
        ws.send(u8);
        return true;
      }
      return false;
    }

    function connect(url) {
      close();
      if (!url) {
        setState("off");
        return;
      }
      if (typeof WebSocket === "undefined") {
        setState("error", "WebSocket unavailable");
        return;
      }
      setState("connecting", url);
      try {
        const sock = new WebSocket(url);
        sock.binaryType = "arraybuffer";
        ws = sock;
        sock.onopen = () => {
          if (ws !== sock) return;
          setState("connected", url);
        };
        sock.onerror = () => {
          if (ws !== sock) return;
          setState("error", "connection error");
        };
        sock.onclose = () => {
          if (ws !== sock) return;
          ws = null;
          setState("off");
          if (hooks.onDisconnect) hooks.onDisconnect();
        };
        sock.onmessage = (ev) => {
          if (ws !== sock || !(ev.data instanceof ArrayBuffer)) return;
          const b = new Uint8Array(ev.data);
          if (b.byteLength < 5) return;
          const type = b[0];
          const id = rd32le(b, 1);
          if (type === MSG_TCP_CONNECTED) {
            if (hooks.onTcpConnected) hooks.onTcpConnected(id);
          } else if (type === MSG_TCP_DATA) {
            if (hooks.onTcpData) hooks.onTcpData(id, b.subarray(5));
          } else if (type === MSG_TCP_CLOSE) {
            const isErr = b.byteLength >= 6 && b[5] !== 0;
            if (hooks.onTcpClose) hooks.onTcpClose(id, isErr);
          } else if (type === MSG_UDP_DATA && b.byteLength >= 11) {
            const port = rd16le(b, 5);
            const srcIp = b.slice(7, 11);
            if (hooks.onUdpData) hooks.onUdpData(id, srcIp, port, b.subarray(11));
          }
        };
      } catch (err) {
        setState("error", err && err.message ? err.message : String(err));
      }
    }

    function close() {
      if (ws) {
        const old = ws;
        ws = null;
        try { old.close(); } catch {}
      }
      if (state !== "off") setState("off");
    }

    function openTcp(id, dstIp, dstPort) {
      const msg = new Uint8Array(11);
      msg[0] = MSG_TCP_OPEN;
      wr32le(msg, 1, id);
      wr16le(msg, 5, dstPort);
      msg.set(dstIp, 7);
      return sendBin(msg);
    }

    function sendTcp(id, data) {
      const msg = new Uint8Array(5 + data.byteLength);
      msg[0] = MSG_TCP_DATA;
      wr32le(msg, 1, id);
      msg.set(data, 5);
      return sendBin(msg);
    }

    function closeTcp(id) {
      const msg = new Uint8Array(6);
      msg[0] = MSG_TCP_CLOSE;
      wr32le(msg, 1, id);
      msg[5] = 0;
      return sendBin(msg);
    }

    function sendUdp(id, dstIp, dstPort, data) {
      const msg = new Uint8Array(11 + data.byteLength);
      msg[0] = MSG_UDP_DATA;
      wr32le(msg, 1, id);
      wr16le(msg, 5, dstPort);
      msg.set(dstIp, 7);
      msg.set(data, 11);
      return sendBin(msg);
    }

    return {
      protocol: "simple-ws",
      connect,
      close,
      isConnected: () => Boolean(ws && ws.readyState === 1),
      getState: () => state,
      openTcp,
      sendTcp,
      closeTcp,
      sendUdp,
    };
  }

  /* Future Wisp protocol extension seam (same interface as createSimpleWsTransport). */
  function createWispTransport(/* hooks */) {
    throw new Error("Wisp transport adapter is not implemented yet; use simple-ws relay.");
  }

  /* --- Virtual L2/L3/L4 Router --- */
  function createVirtualNet({ emitRxFrame, onStatusChange, transportFactory } = {}) {
    let ipId = 1;
    let nextTcpId = 1;
    let nextUdpId = 1;

    const tcpByKey = new Map(); // "dstIp:dstPort:srcPort" -> conn
    const tcpById = new Map();  // id -> conn
    const udpById = new Map();  // id -> { guestIp, guestPort, origDstIp, origDstPort }

    function wrapEthIpv4(dstMac, srcIp, dstIp, proto, l4Payload) {
      const ipLen = 20 + l4Payload.byteLength;
      const frame = new Uint8Array(14 + ipLen);
      frame.set(dstMac, 0);
      frame.set(GW_MAC, 6);
      wr16(frame, 12, ETH_IPV4);

      const ip = 14;
      frame[ip + 0] = 0x45; // IPv4, IHL=5 (20B)
      frame[ip + 1] = 0;
      wr16(frame, ip + 2, ipLen);
      wr16(frame, ip + 4, ipId++ & 0xffff);
      wr16(frame, ip + 6, 0x4000); // DF
      frame[ip + 8] = 64; // TTL
      frame[ip + 9] = proto;
      frame.set(srcIp, ip + 12);
      frame.set(dstIp, ip + 16);
      wr16(frame, ip + 10, inetChecksum(frame, ip, 20));
      frame.set(l4Payload, ip + 20);
      return frame;
    }

    function sendUdpFrame(srcIp, srcPort, dstIp, dstPort, payload) {
      const udpLen = 8 + payload.byteLength;
      const udp = new Uint8Array(udpLen);
      wr16(udp, 0, srcPort);
      wr16(udp, 2, dstPort);
      wr16(udp, 4, udpLen);
      udp.set(payload, 8);
      const csum = inetChecksum(udp, 0, udpLen, tcpPseudoSum(srcIp, dstIp, IP_UDP, udpLen));
      wr16(udp, 6, csum || 0xffff);
      emitRxFrame(wrapEthIpv4(GUEST_MAC, srcIp, dstIp, IP_UDP, udp));
    }

    function sendTcpSegment(conn, flags, payload = null, opts = null) {
      const optLen = opts ? opts.byteLength : 0;
      const hdrLen = 20 + optLen;
      const payLen = payload ? payload.byteLength : 0;
      const tcp = new Uint8Array(hdrLen + payLen);
      wr16(tcp, 0, conn.dstPort);
      wr16(tcp, 2, conn.srcPort);
      wr32(tcp, 4, conn.sndNxt);
      wr32(tcp, 8, (flags & TCP_ACK) ? conn.rcvNxt : 0);
      tcp[12] = (hdrLen / 4) << 4;
      tcp[13] = flags;
      wr16(tcp, 14, 65535); // Advertised receive window
      if (opts) tcp.set(opts, 20);
      if (payload) tcp.set(payload, hdrLen);
      const csum = inetChecksum(tcp, 0, tcp.byteLength, tcpPseudoSum(conn.dstIp, conn.srcIp, IP_TCP, tcp.byteLength));
      wr16(tcp, 16, csum);
      emitRxFrame(wrapEthIpv4(GUEST_MAC, conn.dstIp, conn.srcIp, IP_TCP, tcp));
    }

    function sendTcpRst(srcIp, srcPort, dstIp, dstPort, seq, ack, hasAck) {
      const tcp = new Uint8Array(20);
      wr16(tcp, 0, srcPort);
      wr16(tcp, 2, dstPort);
      wr32(tcp, 4, seq);
      wr32(tcp, 8, hasAck ? ack : 0);
      tcp[12] = 0x50;
      tcp[13] = hasAck ? (TCP_RST | TCP_ACK) : TCP_RST;
      wr16(tcp, 14, 0);
      const csum = inetChecksum(tcp, 0, 20, tcpPseudoSum(srcIp, dstIp, IP_TCP, 20));
      wr16(tcp, 16, csum);
      emitRxFrame(wrapEthIpv4(GUEST_MAC, srcIp, dstIp, IP_TCP, tcp));
    }

    function dropTcp(conn) {
      tcpByKey.delete(conn.key);
      tcpById.delete(conn.id);
      conn.closed = true;
    }

    function drainTcpTx(conn) {
      if (conn.closed || conn.state !== "ESTABLISHED") return;
      while (conn.txQueue.length > 0) {
        const inFlight = (conn.sndNxt - conn.sndUna) >>> 0;
        const avail = conn.peerWnd > inFlight ? conn.peerWnd - inFlight : 0;
        if (avail === 0) break;

        const front = conn.txQueue[0];
        const rem = front.byteLength - conn.txOff;
        const chunkLen = Math.min(rem, avail, TCP_MSS);
        const chunk = front.subarray(conn.txOff, conn.txOff + chunkLen);

        sendTcpSegment(conn, TCP_ACK | TCP_PSH, chunk);
        conn.sndNxt = (conn.sndNxt + chunkLen) >>> 0;
        conn.txOff += chunkLen;
        if (conn.txOff >= front.byteLength) {
          conn.txQueue.shift();
          conn.txOff = 0;
        }
      }
      if (conn.remoteFinPending && conn.txQueue.length === 0 && !conn.finSent) {
        conn.finSent = true;
        sendTcpSegment(conn, TCP_FIN | TCP_ACK);
        conn.sndNxt = (conn.sndNxt + 1) >>> 0;
        conn.state = "FIN_WAIT";
      }
    }

    const hooks = {
      onStatusChange: (status, detail) => {
        if (onStatusChange) onStatusChange(status, detail);
      },
      onDisconnect: () => {
        for (const conn of Array.from(tcpById.values())) {
          if (conn.state === "SYN_SENT") {
            sendTcpRst(conn.dstIp, conn.dstPort, conn.srcIp, conn.srcPort, 0, conn.rcvNxt, true);
          } else {
            sendTcpRst(conn.dstIp, conn.dstPort, conn.srcIp, conn.srcPort, conn.sndNxt, conn.rcvNxt, true);
          }
          dropTcp(conn);
        }
        udpById.clear();
      },
      onTcpConnected: (id) => {
        const conn = tcpById.get(id);
        if (!conn || conn.closed || conn.state !== "SYN_SENT") return;
        conn.state = "SYN_RCVD";
        const mssOpt = new Uint8Array([0x02, 0x04, (TCP_MSS >>> 8) & 0xff, TCP_MSS & 0xff]);
        sendTcpSegment(conn, TCP_SYN | TCP_ACK, null, mssOpt);
        conn.sndNxt = (conn.sndNxt + 1) >>> 0;
      },
      onTcpData: (id, data) => {
        const conn = tcpById.get(id);
        if (!conn || conn.closed || data.byteLength === 0) return;
        conn.txQueue.push(new Uint8Array(data));
        drainTcpTx(conn);
      },
      onTcpClose: (id, isError) => {
        const conn = tcpById.get(id);
        if (!conn || conn.closed) return;
        if (isError && conn.state === "SYN_SENT") {
          sendTcpRst(conn.dstIp, conn.dstPort, conn.srcIp, conn.srcPort, 0, conn.rcvNxt, true);
          dropTcp(conn);
          return;
        }
        conn.remoteFinPending = true;
        drainTcpTx(conn);
      },
      onUdpData: (id, _srcIp, _srcPort, data) => {
        const entry = udpById.get(id);
        if (!entry) return;
        sendUdpFrame(entry.origDstIp, entry.origDstPort, entry.guestIp, entry.guestPort, data);
      },
    };

    const transport = transportFactory ? transportFactory(hooks) : createSimpleWsTransport(hooks);

    function handleArp(frame) {
      if (frame.byteLength < 42) return;
      const oper = rd16(frame, 20);
      if (oper !== 1) return; // Only ARP request
      const sha = frame.subarray(22, 28);
      const spa = frame.subarray(28, 32);
      const tpa = frame.subarray(38, 42);
      // Answer ARP for gateway, DNS, or any non-guest address
      if (eqBytes(tpa, 0, GUEST_IP, 0, 4)) return;

      const reply = new Uint8Array(42);
      reply.set(sha, 0);
      reply.set(GW_MAC, 6);
      wr16(reply, 12, ETH_ARP);
      wr16(reply, 14, 1);      // Ethernet
      wr16(reply, 16, ETH_IPV4);
      reply[18] = 6; reply[19] = 4;
      wr16(reply, 20, 2);      // Reply
      reply.set(GW_MAC, 22);
      reply.set(tpa, 28);
      reply.set(sha, 32);
      reply.set(spa, 38);
      emitRxFrame(reply);
    }

    function handleIcmp(srcIp, dstIp, l4) {
      if (l4.byteLength < 8 || l4[0] !== 8 || l4[1] !== 0) return; // Echo request
      const reply = new Uint8Array(l4);
      reply[0] = 0; // Echo reply
      wr16(reply, 2, 0);
      wr16(reply, 2, inetChecksum(reply, 0, reply.byteLength));
      emitRxFrame(wrapEthIpv4(GUEST_MAC, dstIp, srcIp, IP_ICMP, reply));
    }

    function handleDhcp(srcPort, dhcp) {
      if (dhcp.byteLength < 240 || dhcp[0] !== 1) return; // BOOTREQUEST
      if (rd32(dhcp, 236) !== 0x63825363) return; // Magic cookie

      let msgType = 0;
      let o = 240;
      while (o < dhcp.byteLength) {
        const opt = dhcp[o++];
        if (opt === 255) break;
        if (opt === 0) continue;
        const len = dhcp[o++];
        if (opt === 53 && len >= 1) msgType = dhcp[o];
        o += len;
      }
      if (msgType !== 1 && msgType !== 3) return; // DISCOVER / REQUEST
      const replyType = msgType === 1 ? 2 : 5; // OFFER / ACK

      const out = new Uint8Array(300);
      out[0] = 2; // BOOTREPLY
      out[1] = 1; // Ethernet
      out[2] = 6; // MAC len
      out.set(dhcp.subarray(4, 8), 4);   // xid
      out.set(GUEST_IP, 16);             // yiaddr
      out.set(GW_IP, 20);                // siaddr
      out.set(dhcp.subarray(28, 34), 28);// chaddr
      wr32(out, 236, 0x63825363);
      let p = 240;
      out[p++] = 53; out[p++] = 1; out[p++] = replyType;
      out[p++] = 54; out[p++] = 4; out.set(GW_IP, p); p += 4;
      out[p++] = 51; out[p++] = 4; wr32(out, p, 86400); p += 4;
      out[p++] = 1;  out[p++] = 4; out.set(NETMASK, p); p += 4;
      out[p++] = 3;  out[p++] = 4; out.set(GW_IP, p); p += 4;
      out[p++] = 6;  out[p++] = 4; out.set(DNS_IP, p); p += 4;
      out[p++] = 255;

      const dstIp = (dhcp[10] & 0x80) ? new Uint8Array([255, 255, 255, 255]) : GUEST_IP;
      sendUdpFrame(GW_IP, 67, dstIp, srcPort || 68, out.subarray(0, p));
    }

    function handleUdp(srcIp, dstIp, l4) {
      if (l4.byteLength < 8) return;
      const srcPort = rd16(l4, 0);
      const dstPort = rd16(l4, 2);
      const udpLen = rd16(l4, 4);
      if (udpLen < 8 || udpLen > l4.byteLength) return;
      const payload = l4.subarray(8, udpLen);

      if (dstPort === 67) {
        handleDhcp(srcPort, payload);
        return;
      }

      if (!transport.isConnected()) return;

      const id = nextUdpId++;
      if (udpById.size > 128) {
        const oldest = udpById.keys().next().value;
        udpById.delete(oldest);
      }
      udpById.set(id, {
        guestIp: srcIp.slice(0),
        guestPort: srcPort,
        origDstIp: dstIp.slice(0),
        origDstPort: dstPort,
      });
      transport.sendUdp(id, dstIp, dstPort, payload);
    }

    function handleTcp(srcIp, dstIp, l4) {
      if (l4.byteLength < 20) return;
      const srcPort = rd16(l4, 0);
      const dstPort = rd16(l4, 2);
      const seq = rd32(l4, 4);
      const ack = rd32(l4, 8);
      const hdrLen = ((l4[12] >>> 4) & 0xf) * 4;
      const flags = l4[13];
      const wnd = rd16(l4, 14);
      if (hdrLen < 20 || hdrLen > l4.byteLength) return;
      const payload = l4.subarray(hdrLen);
      const key = `${ipToStr(dstIp)}:${dstPort}:${srcPort}`;

      let conn = tcpByKey.get(key);

      if (flags & TCP_RST) {
        if (conn) {
          transport.closeTcp(conn.id);
          dropTcp(conn);
        }
        return;
      }

      if (flags & TCP_SYN) {
        if (conn) return; // Duplicate SYN
        if (!transport.isConnected()) {
          sendTcpRst(dstIp, dstPort, srcIp, srcPort, 0, (seq + 1) >>> 0, true);
          return;
        }
        const id = nextTcpId++;
        const iss = (Math.floor(Math.random() * 0x7fffffff) + 1000) >>> 0;
        conn = {
          id,
          key,
          srcIp: srcIp.slice(0),
          dstIp: dstIp.slice(0),
          srcPort,
          dstPort,
          state: "SYN_SENT",
          rcvNxt: (seq + 1) >>> 0,
          sndUna: iss,
          sndNxt: iss,
          peerWnd: wnd || 32768,
          txQueue: [],
          txOff: 0,
          remoteFinPending: false,
          finSent: false,
          closed: false,
        };
        tcpByKey.set(key, conn);
        tcpById.set(id, conn);
        if (!transport.openTcp(id, dstIp, dstPort)) {
          sendTcpRst(dstIp, dstPort, srcIp, srcPort, 0, conn.rcvNxt, true);
          dropTcp(conn);
        }
        return;
      }

      if (!conn) {
        if (flags & TCP_ACK) {
          sendTcpRst(dstIp, dstPort, srcIp, srcPort, ack, 0, false);
        }
        return;
      }

      if (flags & TCP_ACK) {
        const diff = (ack - conn.sndUna) | 0;
        if (diff > 0) conn.sndUna = ack;
        conn.peerWnd = wnd;
        if (conn.state === "SYN_RCVD" && ack === conn.sndNxt) {
          conn.state = "ESTABLISHED";
          drainTcpTx(conn);
        } else if (conn.state === "ESTABLISHED") {
          drainTcpTx(conn);
        } else if (conn.state === "FIN_WAIT" && ack === conn.sndNxt) {
          dropTcp(conn);
          return;
        } else if (conn.state === "LAST_ACK" && ack === conn.sndNxt) {
          dropTcp(conn);
          return;
        }
      }

      if (payload.byteLength > 0) {
        const diff = (seq - conn.rcvNxt) | 0;
        if (diff === 0) {
          transport.sendTcp(conn.id, payload);
          conn.rcvNxt = (conn.rcvNxt + payload.byteLength) >>> 0;
          sendTcpSegment(conn, TCP_ACK);
        } else if (diff < 0 && -diff < payload.byteLength) {
          const tail = payload.subarray(-diff);
          transport.sendTcp(conn.id, tail);
          conn.rcvNxt = (conn.rcvNxt + tail.byteLength) >>> 0;
          sendTcpSegment(conn, TCP_ACK);
        } else {
          // Out-of-order or duplicate: re-ACK expected sequence number
          sendTcpSegment(conn, TCP_ACK);
        }
      }

      if (flags & TCP_FIN) {
        const expectedFinSeq = (seq + payload.byteLength) >>> 0;
        if (expectedFinSeq === conn.rcvNxt) {
          conn.rcvNxt = (conn.rcvNxt + 1) >>> 0;
          transport.closeTcp(conn.id);
          if (conn.state === "FIN_WAIT") {
            sendTcpSegment(conn, TCP_ACK);
            dropTcp(conn);
          } else {
            sendTcpSegment(conn, TCP_FIN | TCP_ACK);
            conn.sndNxt = (conn.sndNxt + 1) >>> 0;
            conn.state = "LAST_ACK";
          }
        }
      }
    }

    function onGuestTxFrame(frame) {
      if (frame.byteLength < 14) return;
      const etherType = rd16(frame, 12);
      if (etherType === ETH_ARP) {
        handleArp(frame);
        return;
      }
      if (etherType !== ETH_IPV4 || frame.byteLength < 34) return;
      const ihl = (frame[14] & 0x0f) * 4;
      const totalLen = rd16(frame, 16);
      if (ihl < 20 || 14 + totalLen > frame.byteLength || totalLen < ihl) return;
      const proto = frame[23];
      const srcIp = frame.subarray(26, 30);
      const dstIp = frame.subarray(30, 34);
      const l4 = frame.subarray(14 + ihl, 14 + totalLen);

      if (proto === IP_ICMP) handleIcmp(srcIp, dstIp, l4);
      else if (proto === IP_UDP) handleUdp(srcIp, dstIp, l4);
      else if (proto === IP_TCP) handleTcp(srcIp, dstIp, l4);
    }

    return {
      onGuestTxFrame,
      connectRelay: (url) => transport.connect(url),
      disconnectRelay: () => transport.close(),
      isRelayConnected: () => transport.isConnected(),
      getRelayState: () => transport.getState(),
      reset: () => {
        for (const conn of Array.from(tcpById.values())) {
          transport.closeTcp(conn.id);
        }
        tcpByKey.clear();
        tcpById.clear();
        udpById.clear();
      },
    };
  }

  globalScope.rvemuNet = {
    createVirtualNet,
    createSimpleWsTransport,
    createWispTransport,
    MSG_TCP_OPEN,
    MSG_TCP_CONNECTED,
    MSG_TCP_DATA,
    MSG_TCP_CLOSE,
    MSG_UDP_DATA,
  };
})(typeof self !== "undefined" ? self : globalThis);
