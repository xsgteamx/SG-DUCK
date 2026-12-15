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
// 支持同时连接最多 3 个低延迟客户端（控制通道 /ws + 二进制透传桥 /bridge）
static const int SG_WS_MAX_CLIENTS = 3;
static WiFiServer sgWsServer(81);
static bool sgWsStarted = false;

struct SgWsClient {
  WiFiClient sock;
  bool handshakeDone = false;
  bool authorized = false;
  bool isBridge = false;
  String hsBuf = "";
  unsigned long connectedAt = 0;
};

static SgWsClient sgWsClients[SG_WS_MAX_CLIENTS];

typedef String (*SgWsMessageHandler)(const String& payload, bool& authorized);
typedef void (*SgWsBinaryHandler)(const uint8_t* data, size_t len);
typedef void (*SgWsDisconnectHandler)();
typedef void (*SgWsBridgeTokenConsumedHandler)();

// 默认禁用控制通道 /ws 的 URL ?token= 鉴权（避免长期口令进入 URL/日志）；控制通道统一走首条 JSON 帧鉴权。
// 二进制透传通道 /bridge 仅接受由 bridge_start 签发的一次性 30 秒随机令牌，绝不接受长期 WEB_PASSWORD。
#ifndef SG_WS_ALLOW_QUERY_TOKEN
#define SG_WS_ALLOW_QUERY_TOKEN 0
#endif
// 未在该时间内完成首条帧鉴权的 WebSocket 连接会被主动断开
#ifndef SG_WS_AUTH_TIMEOUT_MS
#define SG_WS_AUTH_TIMEOUT_MS 5000UL
#endif

static bool sgWsConstTimeEquals(const String& a, const char* b) {
  if (!b) return false;
  size_t la = a.length();
  size_t lb = strlen(b);
  if (la == 0 || lb == 0) return false;
  size_t n = (la > lb) ? la : lb;
  uint8_t diff = (la != lb) ? 1 : 0;
  for (size_t i = 0; i < n; i++) {
    uint8_t ca = (i < la) ? (uint8_t)a[i] : 0;
    uint8_t cb = (i < lb) ? (uint8_t)b[i] : 0;
    diff |= (uint8_t)(ca ^ cb);
  }
  return diff == 0;
}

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

static void sgWsSendFrame(WiFiClient& sock, uint8_t firstByte, const uint8_t* data, size_t len) {
  if (!sock.connected()) return;
  uint8_t hdr[10];
  size_t hdrLen = 0;
  hdr[0] = firstByte;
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
  if (len > 0 && data) sock.write(data, len);
}

static void sgWsSendText(WiFiClient& sock, const String& text) {
  sgWsSendFrame(sock, 0x81, reinterpret_cast<const uint8_t*>(text.c_str()), text.length());
}

static bool sgWsHasActiveBridge() {
  for (int i = 0; i < SG_WS_MAX_CLIENTS; i++) {
    SgWsClient& c = sgWsClients[i];
    if (c.sock && c.sock.connected() && c.handshakeDone && c.authorized && c.isBridge) return true;
  }
  return false;
}

static bool sgWsSendBridgeBinary(const uint8_t* data, size_t len) {
  if (!data || len == 0) return false;
  bool sent = false;
  for (int i = 0; i < SG_WS_MAX_CLIENTS; i++) {
    SgWsClient& c = sgWsClients[i];
    if (c.sock && c.sock.connected() && c.handshakeDone && c.authorized && c.isBridge) {
      sgWsSendFrame(c.sock, 0x82, data, len);
      sent = true;
    }
  }
  return sent;
}

static void sgWsCloseBridgeClients() {
  for (int i = 0; i < SG_WS_MAX_CLIENTS; i++) {
    SgWsClient& c = sgWsClients[i];
    if (c.isBridge) {
      if (c.sock && c.sock.connected()) {
        uint8_t closeFrame[2] = {0x88, 0x00};
        c.sock.write(closeFrame, 2);
      }
      c.sock.stop();
      c.handshakeDone = false;
      c.authorized = false;
      c.isBridge = false;
      c.hsBuf = "";
    }
  }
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

static String sgWsUrlDecode(const String& s) {
  String out;
  out.reserve(s.length());
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '%' && i + 2 < s.length()) {
      char h1 = s[i + 1], h2 = s[i + 2];
      auto hexVal = [](char h) -> int {
        if (h >= '0' && h <= '9') return h - '0';
        if (h >= 'a' && h <= 'f') return h - 'a' + 10;
        if (h >= 'A' && h <= 'F') return h - 'A' + 10;
        return -1;
      };
      int v1 = hexVal(h1), v2 = hexVal(h2);
      if (v1 >= 0 && v2 >= 0) {
        out += (char)((v1 << 4) | v2);
        i += 2;
        continue;
      }
    } else if (c == '+') {
      out += ' ';
      continue;
    }
    out += c;
  }
  return out;
}

static bool sgWsIsBridgePath(const String& reqLine) {
  int sp1 = reqLine.indexOf(' ');
  if (sp1 < 0) return false;
  int sp2 = reqLine.indexOf(' ', sp1 + 1);
  String target = (sp2 > sp1) ? reqLine.substring(sp1 + 1, sp2) : reqLine.substring(sp1 + 1);
  int qPos = target.indexOf('?');
  String path = (qPos >= 0) ? target.substring(0, qPos) : target;
  return path == "/bridge";
}

static bool sgWsCheckQueryToken(const String& reqLine, const char* expectedToken, const char* altToken = nullptr) {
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
      String raw = part.substring(6);
      String dec = sgWsUrlDecode(raw);
      if (expectedToken && expectedToken[0] &&
          (sgWsConstTimeEquals(raw, expectedToken) || sgWsConstTimeEquals(dec, expectedToken))) return true;
      if (altToken && altToken[0] &&
          (sgWsConstTimeEquals(raw, altToken) || sgWsConstTimeEquals(dec, altToken))) return true;
    }
    if (amp < 0) break;
    start = amp + 1;
  }
  return false;
}

static void sgWsProcess(const char* expectedToken,
                        SgWsMessageHandler onMessage,
                        SgWsBinaryHandler onBinary = nullptr,
                        const char* oneTimeBridgeToken = nullptr,
                        SgWsDisconnectHandler onDisconnect = nullptr,
                        SgWsBridgeTokenConsumedHandler onBridgeTokenConsumed = nullptr) {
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
      // 优先淘汰未鉴权连接，其次淘汰最旧的非桥接连接，避免挤掉正在透传的桥接会话
      int unauthIdx = -1;
      int oldestNonBridge = -1;
      int oldestIdx = 0;
      for (int i = 0; i < SG_WS_MAX_CLIENTS; i++) {
        if (!sgWsClients[i].authorized) {
          if (unauthIdx < 0 || (long)(sgWsClients[i].connectedAt - sgWsClients[unauthIdx].connectedAt) < 0) {
            unauthIdx = i;
          }
        }
        if (!sgWsClients[i].isBridge) {
          if (oldestNonBridge < 0 || (long)(sgWsClients[i].connectedAt - sgWsClients[oldestNonBridge].connectedAt) < 0) {
            oldestNonBridge = i;
          }
        }
        if ((long)(sgWsClients[i].connectedAt - sgWsClients[oldestIdx].connectedAt) < 0) {
          oldestIdx = i;
        }
      }
      slot = (unauthIdx >= 0) ? unauthIdx : ((oldestNonBridge >= 0) ? oldestNonBridge : oldestIdx);
      if (onDisconnect && sgWsClients[slot].handshakeDone && sgWsClients[slot].authorized && !sgWsClients[slot].isBridge) {
        onDisconnect();
      }
      sgWsClients[slot].sock.stop();
    }
    sgWsClients[slot].sock = incoming;
    sgWsClients[slot].handshakeDone = false;
    sgWsClients[slot].authorized = false;
    sgWsClients[slot].isBridge = false;
    sgWsClients[slot].hsBuf = "";
    sgWsClients[slot].connectedAt = millis();
  }

  for (int i = 0; i < SG_WS_MAX_CLIENTS; i++) {
    SgWsClient& c = sgWsClients[i];
    if (!c.sock.connected()) {
      if (onDisconnect && c.handshakeDone && c.authorized) onDisconnect();
      c.sock.stop();
      c.handshakeDone = false;
      c.authorized = false;
      c.isBridge = false;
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
      // 校验 URL ?token= 精确参数边界与路径（/bridge 为二进制透传桥，必须携带有效 token）
      int lineEnd = c.hsBuf.indexOf("\r\n");
      String reqLine = (lineEnd > 0) ? c.hsBuf.substring(0, lineEnd) : "";
      c.isBridge = sgWsIsBridgePath(reqLine);
      if (c.isBridge) {
        // /bridge 仅允许已鉴权 bridge_start 签发的一次性短期随机令牌，拒绝长期 WEB_PASSWORD
        if (oneTimeBridgeToken && oneTimeBridgeToken[0] &&
            sgWsCheckQueryToken(reqLine, oneTimeBridgeToken, nullptr)) {
          c.authorized = true;
          if (onBridgeTokenConsumed) onBridgeTokenConsumed();
        } else {
          c.sock.print("HTTP/1.1 401 Unauthorized\r\nConnection: close\r\n\r\n");
          c.sock.stop();
          c.isBridge = false;
          c.hsBuf = "";
          continue;
        }
        // 只保留最新一个 /bridge 会话，断开旧的残留连接
        for (int j = 0; j < SG_WS_MAX_CLIENTS; j++) {
          if (j != i && sgWsClients[j].isBridge) {
            sgWsClients[j].sock.stop();
            sgWsClients[j].handshakeDone = false;
            sgWsClients[j].authorized = false;
            sgWsClients[j].isBridge = false;
            sgWsClients[j].hsBuf = "";
          }
        }
      } else {
#if SG_WS_ALLOW_QUERY_TOKEN
        if (sgWsCheckQueryToken(reqLine, expectedToken, nullptr)) {
          c.authorized = true;
        }
#else
        (void)expectedToken;
#endif
      }

      // 提取 Sec-WebSocket-Key（不区分大小写）
      String lower = c.hsBuf;
      lower.toLowerCase();
      int kPos = lower.indexOf("sec-websocket-key:");
      if (kPos < 0) {
        c.sock.stop();
        c.isBridge = false;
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

    if (!c.authorized && (millis() - c.connectedAt) > SG_WS_AUTH_TIMEOUT_MS) {
      c.sock.stop();
      continue;
    }

    // 处理已握手客户端帧（透传通道每轮最多处理 8 帧以提升吞吐）
    int maxFrames = c.isBridge ? 8 : 4;
    for (int f = 0; f < maxFrames && c.sock.available() >= 2; f++) {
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

      uint8_t* rawBuf = nullptr;
      if (plen > 0) {
        rawBuf = (uint8_t*)(psramFound() ? ps_malloc((size_t)plen + 1) : malloc((size_t)plen + 1));
        if (!rawBuf) rawBuf = (uint8_t*)malloc((size_t)plen + 1);
        if (!rawBuf) { c.sock.stop(); break; }
        bool ok = sgWsReadExact(c.sock, rawBuf, (size_t)plen, 120);
        if (!ok) {
          free(rawBuf);
          c.sock.stop();
          break;
        }
        if (masked) {
          for (size_t k = 0; k < (size_t)plen; k++) rawBuf[k] ^= maskKey[k & 3];
        }
        rawBuf[plen] = 0;
      }

      if (opcode == 0x8) { // Close
        if (rawBuf) free(rawBuf);
        uint8_t closeFrame[2] = {0x88, 0x00};
        c.sock.write(closeFrame, 2);
        c.sock.stop();
        c.isBridge = false;
        break;
      }
      if (opcode == 0x9) { // Ping -> Pong
        size_t pongLen = (plen < 126) ? (size_t)plen : 0;
        sgWsSendFrame(c.sock, 0x8A, rawBuf, pongLen);
        if (rawBuf) free(rawBuf);
        continue;
      }
      if (opcode == 0x2 && c.isBridge && c.authorized && onBinary && rawBuf && plen > 0) {
        onBinary(rawBuf, (size_t)plen);
        free(rawBuf);
        continue;
      }
      if (opcode == 0x1 && onMessage && rawBuf && plen > 0) {
        String payload(reinterpret_cast<const char*>(rawBuf));
        free(rawBuf);
        String reply = onMessage(payload, c.authorized);
        if (reply.length() > 0) {
          sgWsSendText(c.sock, reply);
        }
        continue;
      }
      if (rawBuf) free(rawBuf);
    }
  }
}
