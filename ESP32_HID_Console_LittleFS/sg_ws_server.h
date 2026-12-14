#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <mbedtls/sha1.h>
#include <mbedtls/base64.h>

// ===================== mDNS / Wake-on-LAN / Webhook / 零依赖 RFC6455 WebSocket =====================

static bool sgMdnsStarted = false;
static String sgMdnsActiveHost = "";

static void sgEnsureMdns(const String& hostName) {
  String clean = hostName;
  clean.trim();
  clean.toLowerCase();
  if (!clean.length()) clean = "sgduck";
  if (sgMdnsStarted && sgMdnsActiveHost == clean) return;
  if (sgMdnsStarted) {
    MDNS.end();
    sgMdnsStarted = false;
  }
  if (MDNS.begin(clean.c_str())) {
    MDNS.addService("http", "tcp", 80);
    MDNS.addService("ws", "tcp", 81);
    sgMdnsStarted = true;
    sgMdnsActiveHost = clean;
  }
}

// Wake-on-LAN: 6x 0xFF + 16x MAC -> UDP 255.255.255.255:9
static bool sgSendWakeOnLan(const String& macStr, const String& broadcastIp = "255.255.255.255", uint16_t port = 9) {
  uint8_t mac[6];
  String hex = "";
  for (size_t i = 0; i < macStr.length(); i++) {
    char c = macStr[i];
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
      hex += c;
    }
  }
  if (hex.length() != 12) return false;
  for (int i = 0; i < 6; i++) {
    mac[i] = (uint8_t)strtoul(hex.substring(i * 2, i * 2 + 2).c_str(), nullptr, 16);
  }

  uint8_t pkt[102];
  memset(pkt, 0xFF, 6);
  for (int i = 0; i < 16; i++) {
    memcpy(pkt + 6 + i * 6, mac, 6);
  }

  IPAddress ip(255, 255, 255, 255);
  if (broadcastIp.length()) ip.fromString(broadcastIp);

  WiFiUDP udp;
  if (!udp.beginPacket(ip, port)) return false;
  udp.write(pkt, sizeof(pkt));
  return udp.endPacket() == 1;
}

// Webhook HTTP Trigger (GET / POST)
static int sgTriggerWebhook(const String& url, const String& method, const String& body, String* outResp = nullptr) {
  if (!url.startsWith("http://") && !url.startsWith("https://")) return -1;
  if (WiFi.status() != WL_CONNECTED) return -2;
  HTTPClient http;
  http.setTimeout(3500);
  if (!http.begin(url)) return -3;
  int code = -4;
  String m = method;
  m.toUpperCase();
  if (m == "POST") {
    http.addHeader("Content-Type", "application/json");
    code = http.POST(body.length() ? body : "{}");
  } else {
    code = http.GET();
  }
  if (outResp && code > 0) {
    String payload = http.getString();
    if (payload.length() > 256) payload = payload.substring(0, 256);
    *outResp = payload;
  }
  http.end();
  return code;
}

// ===================== 零依赖轻量 RFC 6455 WebSocket 服务器（端口 81） =====================
// 支持同时连接最多 2 个低延迟客户端（Web 触控板 / 手机飞鼠 / 软件 KVM）
static const int SG_WS_MAX_CLIENTS = 2;
static WiFiServer sgWsServer(81);
static bool sgWsStarted = false;

struct SgWsClient {
  WiFiClient sock;
  bool handshakeDone = false;
  bool authorized = false;
  String hsBuf = "";
  unsigned long connectedAt = 0;
};

static SgWsClient sgWsClients[SG_WS_MAX_CLIENTS];

typedef String (*SgWsMessageHandler)(const String& payload, bool& authorized);

static void sgWsBegin() {
  if (sgWsStarted) return;
  sgWsServer.begin();
  sgWsServer.setNoDelay(true);
  sgWsStarted = true;
}

static String sgWsComputeAccept(const String& clientKey) {
  String combined = clientKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  uint8_t sha[20];
  mbedtls_sha1(reinterpret_cast<const unsigned char*>(combined.c_str()), combined.length(), sha);
  unsigned char b64[40];
  size_t olen = 0;
  mbedtls_base64_encode(b64, sizeof(b64), &olen, sha, 20);
  b64[olen] = 0;
  return String(reinterpret_cast<const char*>(b64));
}

static void sgWsSendText(WiFiClient& sock, const String& text) {
  if (!sock.connected()) return;
  size_t len = text.length();
  uint8_t hdr[10];
  size_t hdrLen = 0;
  hdr[0] = 0x81; // FIN + Text
  if (len < 126) {
    hdr[1] = (uint8_t)len;
    hdrLen = 2;
  } else if (len <= 65535) {
    hdr[1] = 126;
    hdr[2] = (uint8_t)((len >> 8) & 0xFF);
    hdr[3] = (uint8_t)(len & 0xFF);
    hdrLen = 4;
  } else {
    return;
  }
  sock.write(hdr, hdrLen);
  sock.write(reinterpret_cast<const uint8_t*>(text.c_str()), len);
}

static int sgWsActiveCount() {
  int cnt = 0;
  for (int i = 0; i < SG_WS_MAX_CLIENTS; i++) {
    if (sgWsClients[i].sock && sgWsClients[i].sock.connected() && sgWsClients[i].handshakeDone) cnt++;
  }
  return cnt;
}

static bool sgWsReadExact(WiFiClient& sock, uint8_t* dst, size_t len, unsigned long timeoutMs = 60) {
  size_t got = 0;
  unsigned long start = millis();
  while (got < len && (millis() - start) < timeoutMs && sock.connected()) {
    int av = sock.available();
    if (av > 0) {
      int n = sock.read(dst + got, min((size_t)av, len - got));
      if (n > 0) got += (size_t)n;
    } else {
      delay(1);
    }
  }
  return got == len;
}

static bool sgWsCheckQueryToken(const String& reqLine, const char* expectedToken) {
  if (!expectedToken || !expectedToken[0]) return false;
  int sp1 = reqLine.indexOf(' ');
  if (sp1 < 0) return false;
  int sp2 = reqLine.indexOf(' ', sp1 + 1);
  String target = (sp2 > sp1) ? reqLine.substring(sp1 + 1, sp2) : reqLine.substring(sp1 + 1);
  int qPos = target.indexOf('?');
  if (qPos < 0) return false;
  String query = target.substring(qPos + 1);
  int start = 0;
  while (start <= (int)query.length()) {
    int amp = query.indexOf('&', start);
    String part = (amp < 0) ? query.substring(start) : query.substring(start, amp);
    if (part.startsWith("token=")) {
      if (part.substring(6) == expectedToken) return true;
    }
    if (amp < 0) break;
    start = amp + 1;
  }
  return false;
}

static void sgWsProcess(const char* expectedToken, SgWsMessageHandler onMessage) {
  if (!sgWsStarted) return;

  // 接入新连接
  WiFiClient incoming = sgWsServer.accept();
  if (incoming) {
    incoming.setNoDelay(true);
    int slot = -1;
    for (int i = 0; i < SG_WS_MAX_CLIENTS; i++) {
      if (!sgWsClients[i].sock || !sgWsClients[i].sock.connected()) {
        slot = i;
        break;
      }
    }
    if (slot < 0) {
      // 优先淘汰未鉴权连接，避免未授权探测挤掉已登录控制台
      int unauthIdx = -1;
      int oldestIdx = 0;
      for (int i = 0; i < SG_WS_MAX_CLIENTS; i++) {
        if (!sgWsClients[i].authorized) {
          if (unauthIdx < 0 || (long)(sgWsClients[i].connectedAt - sgWsClients[unauthIdx].connectedAt) < 0) {
            unauthIdx = i;
          }
        }
        if ((long)(sgWsClients[i].connectedAt - sgWsClients[oldestIdx].connectedAt) < 0) {
          oldestIdx = i;
        }
      }
      slot = (unauthIdx >= 0) ? unauthIdx : oldestIdx;
      sgWsClients[slot].sock.stop();
    }
    sgWsClients[slot].sock = incoming;
    sgWsClients[slot].handshakeDone = false;
    sgWsClients[slot].authorized = false;
    sgWsClients[slot].hsBuf = "";
    sgWsClients[slot].connectedAt = millis();
  }

  for (int i = 0; i < SG_WS_MAX_CLIENTS; i++) {
    SgWsClient& c = sgWsClients[i];
    if (!c.sock) continue;
    if (!c.sock.connected()) {
      c.sock.stop();
      c.handshakeDone = false;
      c.authorized = false;
      c.hsBuf = "";
      continue;
    }

    if (!c.handshakeDone) {
      while (c.sock.available() > 0 && c.hsBuf.length() < 1536) {
        c.hsBuf += (char)c.sock.read();
      }
      int endIdx = c.hsBuf.indexOf("\r\n\r\n");
      if (endIdx < 0) {
        if (millis() - c.connectedAt > 3000) {
          c.sock.stop();
          c.hsBuf = "";
        }
        continue;
      }
      // 校验 URL ?token= 精确参数边界（可选，也可在首条 JSON 消息里带 token）
      int lineEnd = c.hsBuf.indexOf("\r\n");
      String reqLine = (lineEnd > 0) ? c.hsBuf.substring(0, lineEnd) : "";
      if (sgWsCheckQueryToken(reqLine, expectedToken)) {
        c.authorized = true;
      }

      // 提取 Sec-WebSocket-Key（不区分大小写）
      String lower = c.hsBuf;
      lower.toLowerCase();
      int kPos = lower.indexOf("sec-websocket-key:");
      if (kPos < 0) {
        c.sock.stop();
        c.hsBuf = "";
        continue;
      }
      int kEnd = c.hsBuf.indexOf("\r\n", kPos);
      String key = c.hsBuf.substring(kPos + 18, kEnd);
      key.trim();
      String accept = sgWsComputeAccept(key);
      String resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
      c.sock.print(resp);
      c.handshakeDone = true;
      c.hsBuf = "";
      continue;
    }

    // 处理已握手客户端帧（每轮最多 4 帧，兼顾低延迟与主循环流畅）
    for (int f = 0; f < 4 && c.sock.available() >= 2; f++) {
      uint8_t h2[2];
      if (!sgWsReadExact(c.sock, h2, 2, 20)) break;
      uint8_t opcode = h2[0] & 0x0F;
      bool masked = (h2[1] & 0x80) != 0;
      uint64_t plen = (uint64_t)(h2[1] & 0x7F);
      if (plen == 126) {
        uint8_t ext[2];
        if (!sgWsReadExact(c.sock, ext, 2, 30)) { c.sock.stop(); break; }
        plen = ((uint64_t)ext[0] << 8) | ext[1];
      } else if (plen == 127) {
        uint8_t ext[8];
        if (!sgWsReadExact(c.sock, ext, 8, 30)) { c.sock.stop(); break; }
        plen = 0;
        for (int b = 0; b < 8; b++) plen = (plen << 8) | ext[b];
      }

      size_t maxFrameLen = c.authorized ? 32768 : 512;
      if (plen > maxFrameLen) {
        c.sock.stop();
        break;
      }

      uint8_t maskKey[4] = {0};
      if (masked && !sgWsReadExact(c.sock, maskKey, 4, 30)) {
        c.sock.stop();
        break;
      }

      String payload = "";
      if (plen > 0) {
        char* buf = (char*)(psramFound() ? ps_malloc((size_t)plen + 1) : malloc((size_t)plen + 1));
        if (!buf) buf = (char*)malloc((size_t)plen + 1);
        if (!buf) { c.sock.stop(); break; }
        bool ok = sgWsReadExact(c.sock, reinterpret_cast<uint8_t*>(buf), (size_t)plen, 120);
        if (!ok) {
          free(buf);
          c.sock.stop();
          break;
        }
        if (masked) {
          for (size_t k = 0; k < (size_t)plen; k++) buf[k] ^= maskKey[k & 3];
        }
        buf[plen] = 0;
        payload = String(buf);
        free(buf);
      }

      if (opcode == 0x8) { // Close
        uint8_t closeFrame[2] = {0x88, 0x00};
        c.sock.write(closeFrame, 2);
        c.sock.stop();
        break;
      }
      if (opcode == 0x9) { // Ping -> Pong
        uint8_t pongHdr[2] = {0x8A, (uint8_t)(payload.length() < 126 ? payload.length() : 0)};
        c.sock.write(pongHdr, 2);
        if (pongHdr[1] > 0) c.sock.write(reinterpret_cast<const uint8_t*>(payload.c_str()), pongHdr[1]);
        continue;
      }
      if (opcode == 0x1 && onMessage && payload.length() > 0) {
        String reply = onMessage(payload, c.authorized);
        if (reply.length() > 0) {
          sgWsSendText(c.sock, reply);
        }
      }
    }
  }
}
