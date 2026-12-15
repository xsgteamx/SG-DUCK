// ===================== Shared Codec & Presets =====================
const MAX_B64_PICK_BYTES = 2 * 1024 * 1024;
const MAX_B64_FINAL_BYTES = 512 * 1024;
const MAX_SEND_PAYLOAD_CHARS = 950000;

const SPEED_PRESETS = {
  anti_jitter: { label: "特殊防抖动模式", charDelay: 25, riskDelay: 45, lineDelay: 140, lineStartDelay: 20, chunkSize: 64,  chunkDelay: 120, keyHold: 6 },
  safe:        { label: "保守 20ms",      charDelay: 20, riskDelay: 20, lineDelay: 100, lineStartDelay: 0,  chunkSize: 76,  chunkDelay: 50,  keyHold: 3 },
  normal:      { label: "推荐 10ms",      charDelay: 10, riskDelay: 10, lineDelay: 50,  lineStartDelay: 0,  chunkSize: 76,  chunkDelay: 30,  keyHold: 2 },
  fast:        { label: "激进 5ms",       charDelay: 5,  riskDelay: 5,  lineDelay: 30,  lineStartDelay: 0,  chunkSize: 76,  chunkDelay: 20,  keyHold: 0 },
  extreme:     { label: "极限 2ms",       charDelay: 2,  riskDelay: 2,  lineDelay: 20,  lineStartDelay: 0,  chunkSize: 76,  chunkDelay: 10,  keyHold: 0 },
  turbo:       { label: "狂暴 1ms",       charDelay: 1,  riskDelay: 1,  lineDelay: 5,   lineStartDelay: 0,  chunkSize: 76,  chunkDelay: 0,   keyHold: 0 },
  max:         { label: "硬件极速 0ms",   charDelay: 0,  riskDelay: 0,  lineDelay: 2,   lineStartDelay: 0,  chunkSize: 240, chunkDelay: 0,   keyHold: 0 }
};

function escapeHtml(s) {
  return String(s || "")
    .replaceAll("&", "&amp;")
    .replaceAll("<", "&lt;")
    .replaceAll(">", "&gt;")
    .replaceAll('"', "&quot;")
    .replaceAll("'", "&#39;");
}

function isChineseChar(ch) {
  return /[\u3400-\u9FFF\uF900-\uFAFF]/.test(ch);
}

function normalizeBase64(text, lineLength = 76) {
  const pure = String(text || "").replace(/[^A-Za-z0-9+/=]/g, "");
  if (!pure) return "";
  return pure.replace(new RegExp("(.{" + lineLength + "})", "g"), "$1\n").trimEnd();
}

function skipChineseChars(text) {
  return Array.from(String(text || "")).filter((ch) => !isChineseChar(ch)).join("");
}

function convertChineseToUnicode(text) {
  let out = "";
  const s = String(text || "");
  for (let i = 0; i < s.length; i++) {
    const c = s.charCodeAt(i);
    out += c > 127 ? ("\\u" + c.toString(16).padStart(4, "0")) : s[i];
  }
  return out;
}

function sha256Hex(bytes) {
  const K = [
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
  ];
  const H = [0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19];
  const len = bytes.length, bitLen = len * 8, padLen = ((len + 9 + 63) & ~63);
  const buf = new Uint8Array(padLen);
  buf.set(bytes);
  buf[len] = 0x80;
  const dv = new DataView(buf.buffer);
  dv.setUint32(padLen - 8, Math.floor(bitLen / 0x100000000), false);
  dv.setUint32(padLen - 4, bitLen >>> 0, false);
  const w = new Uint32Array(64);
  for (let off = 0; off < padLen; off += 64) {
    for (let i = 0; i < 16; i++) w[i] = dv.getUint32(off + i * 4, false);
    for (let i = 16; i < 64; i++) {
      const s0 = ((w[i - 15] >>> 7) | (w[i - 15] << 25)) ^ ((w[i - 15] >>> 18) | (w[i - 15] << 14)) ^ (w[i - 15] >>> 3);
      const s1 = ((w[i - 2] >>> 17) | (w[i - 2] << 15)) ^ ((w[i - 2] >>> 19) | (w[i - 2] << 13)) ^ (w[i - 2] >>> 10);
      w[i] = (w[i - 16] + s0 + w[i - 7] + s1) >>> 0;
    }
    let [a, b, c, d, e, f, g, h] = H;
    for (let i = 0; i < 64; i++) {
      const S1 = ((e >>> 6) | (e << 26)) ^ ((e >>> 11) | (e << 21)) ^ ((e >>> 25) | (e << 7));
      const ch = (e & f) ^ ((~e) & g);
      const t1 = (h + S1 + ch + K[i] + w[i]) >>> 0;
      const S0 = ((a >>> 2) | (a << 30)) ^ ((a >>> 13) | (a << 19)) ^ ((a >>> 22) | (a << 10));
      const maj = (a & b) ^ (a & c) ^ (b & c);
      const t2 = (S0 + maj) >>> 0;
      h = g; g = f; f = e; e = (d + t1) >>> 0; d = c; c = b; b = a; a = (t1 + t2) >>> 0;
    }
    H[0] = (H[0] + a) >>> 0; H[1] = (H[1] + b) >>> 0; H[2] = (H[2] + c) >>> 0; H[3] = (H[3] + d) >>> 0;
    H[4] = (H[4] + e) >>> 0; H[5] = (H[5] + f) >>> 0; H[6] = (H[6] + g) >>> 0; H[7] = (H[7] + h) >>> 0;
  }
  return H.map((x) => x.toString(16).padStart(8, "0")).join("");
}

function bytesToBase64(bytes) {
  let bin = "";
  const step = 0x8000;
  for (let i = 0; i < bytes.length; i += step) {
    bin += String.fromCharCode.apply(null, bytes.subarray(i, i + step));
  }
  return btoa(bin);
}

function base64ToBytes(pureB64) {
  const bin = atob(pureB64.replace(/\s+/g, ""));
  const arr = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) arr[i] = bin.charCodeAt(i);
  return arr;
}

async function gzipBytes(bytes) {
  if (typeof CompressionStream === "undefined") return null;
  const stream = new Blob([bytes]).stream().pipeThrough(new CompressionStream("gzip"));
  const buf = await new Response(stream).arrayBuffer();
  return new Uint8Array(buf);
}

function sanitizeTargetFilename(name) {
  const base = String(name || "").replace(/^.*[\\/]/, "").replace(/['"`$\r\n;&|<>]/g, "_").trim();
  return base || "sg_file.bin";
}

function formatDurationText(sec) {
  if (sec < 60) return sec + " 秒";
  const m = Math.floor(sec / 60), s = sec % 60;
  return m + " 分 " + s + " 秒";
}

function formatBytes(bytes) {
  if (bytes < 1024) return bytes + " B";
  if (bytes < 1024 * 1024) return (bytes / 1024).toFixed(1) + " KB";
  return (bytes / 1024 / 1024).toFixed(2) + " MB";
}

function estimateTypingSeconds(len, cfg) {
  const hold = Math.max(0, Number(cfg.keyHold || 0));
  const c = Math.max(1.5, Number(cfg.charDelay || 0) + hold + 1.5);
  const cs = Math.max(1, Number(cfg.chunkSize || 76));
  const cd = Math.max(0, Number(cfg.chunkDelay || 0));
  const ld = Math.max(0, Number(cfg.lineDelay || 0)) + Math.max(0, Number(cfg.lineStartDelay || 0));
  const lines = Math.ceil(len / 76);
  const chunks = Math.ceil(len / cs);
  return Math.ceil((Number(cfg.startDelay || 2000) + len * c + lines * ld + chunks * cd) / 1000);
}
