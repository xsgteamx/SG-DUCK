// ===================== Shared Codec, Presets & SGBOX (AES-256-GCM) =====================
const MAX_B64_PICK_BYTES = 2 * 1024 * 1024;
const MAX_B64_FINAL_BYTES = 512 * 1024;
const MAX_SEND_PAYLOAD_CHARS = 950000;

const SGBOX_BEGIN = "-----BEGIN SGBOX-----";
const SGBOX_END = "-----END SGBOX-----";
const SGBOX_PBKDF2_ITERS = 20000;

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

const _SHA256_K = new Uint32Array([
  0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
  0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
  0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
  0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
  0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
  0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
  0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
  0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
]);

function sha256Bytes(bytes) {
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
      const t1 = (h + S1 + ch + _SHA256_K[i] + w[i]) >>> 0;
      const S0 = ((a >>> 2) | (a << 30)) ^ ((a >>> 13) | (a << 19)) ^ ((a >>> 22) | (a << 10));
      const maj = (a & b) ^ (a & c) ^ (b & c);
      const t2 = (S0 + maj) >>> 0;
      h = g; g = f; f = e; e = (d + t1) >>> 0; d = c; c = b; b = a; a = (t1 + t2) >>> 0;
    }
    H[0] = (H[0] + a) >>> 0; H[1] = (H[1] + b) >>> 0; H[2] = (H[2] + c) >>> 0; H[3] = (H[3] + d) >>> 0;
    H[4] = (H[4] + e) >>> 0; H[5] = (H[5] + f) >>> 0; H[6] = (H[6] + g) >>> 0; H[7] = (H[7] + h) >>> 0;
  }
  const out = new Uint8Array(32);
  const odv = new DataView(out.buffer);
  for (let i = 0; i < 8; i++) odv.setUint32(i * 4, H[i], false);
  return out;
}

function sha256Hex(bytes) {
  const out = sha256Bytes(bytes);
  let hex = "";
  for (let i = 0; i < out.length; i++) hex += out[i].toString(16).padStart(2, "0");
  return hex;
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

const MAX_SGBOX_DECOMPRESSED_BYTES = 16 * 1024 * 1024;

async function gunzipBytes(bytes, maxBytes = MAX_SGBOX_DECOMPRESSED_BYTES) {
  if (typeof DecompressionStream === "undefined") return null;
  const stream = new Blob([bytes]).stream().pipeThrough(new DecompressionStream("gzip"));
  const reader = stream.getReader();
  const chunks = [];
  let total = 0;
  try {
    while (true) {
      const { value, done } = await reader.read();
      if (done) break;
      if (value && value.byteLength) {
        total += value.byteLength;
        if (total > maxBytes) {
          try { await reader.cancel(); } catch (_) {}
          throw new Error("解压后体积超过安全上限 (" + Math.round(maxBytes / 1024 / 1024) + " MB)，已中止防 gzip 炸弹");
        }
        chunks.push(value);
      }
    }
  } finally {
    try { reader.releaseLock(); } catch (_) {}
  }
  const out = new Uint8Array(total);
  let off = 0;
  for (const c of chunks) { out.set(c, off); off += c.byteLength; }
  return out;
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

// ===================== Pure-JS + WebCrypto PBKDF2-SHA256 & AES-256-GCM =====================
function _randomBytes(n) {
  const out = new Uint8Array(n);
  if (typeof crypto !== "undefined" && typeof crypto.getRandomValues === "function") {
    crypto.getRandomValues(out);
    return out;
  }
  throw new Error("当前环境缺少密码学安全随机数源 (crypto.getRandomValues)，已拒绝生成不安全加密参数");
}

function _hmacSha256(keyBytes, msgBytes) {
  let k = keyBytes;
  if (k.length > 64) k = sha256Bytes(k);
  const ipad = new Uint8Array(64 + msgBytes.length);
  const opad = new Uint8Array(64 + 32);
  for (let i = 0; i < 64; i++) {
    const kb = i < k.length ? k[i] : 0;
    ipad[i] = kb ^ 0x36;
    opad[i] = kb ^ 0x5c;
  }
  ipad.set(msgBytes, 64);
  opad.set(sha256Bytes(ipad), 64);
  return sha256Bytes(opad);
}

function _pbkdf2Sha256Pure(passwordBytes, salt, iterations, dkLen = 32) {
  const blocks = Math.ceil(dkLen / 32);
  const out = new Uint8Array(blocks * 32);
  const sb = new Uint8Array(salt.length + 4);
  sb.set(salt, 0);
  const sdv = new DataView(sb.buffer);
  for (let b = 1; b <= blocks; b++) {
    sdv.setUint32(salt.length, b, false);
    let u = _hmacSha256(passwordBytes, sb);
    const t = new Uint8Array(u);
    for (let i = 1; i < iterations; i++) {
      u = _hmacSha256(passwordBytes, u);
      for (let j = 0; j < 32; j++) t[j] ^= u[j];
    }
    out.set(t, (b - 1) * 32);
  }
  return out.subarray(0, dkLen);
}

const _AES_SBOX = new Uint8Array([
  0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
  0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
  0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
  0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
  0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
  0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
  0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
  0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
  0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
  0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
  0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
  0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
  0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
  0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
  0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
  0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
]);
const _AES_RCON = [0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40];

function _aes256ExpandKey(key) {
  const rk = new Uint8Array(240);
  rk.set(key.subarray(0, 32), 0);
  let rconIdx = 0;
  for (let i = 32; i < 240; i += 4) {
    let t0 = rk[i - 4], t1 = rk[i - 3], t2 = rk[i - 2], t3 = rk[i - 1];
    if ((i & 31) === 0) {
      const tmp = t0;
      t0 = _AES_SBOX[t1] ^ _AES_RCON[rconIdx++];
      t1 = _AES_SBOX[t2];
      t2 = _AES_SBOX[t3];
      t3 = _AES_SBOX[tmp];
    } else if ((i & 31) === 16) {
      t0 = _AES_SBOX[t0]; t1 = _AES_SBOX[t1]; t2 = _AES_SBOX[t2]; t3 = _AES_SBOX[t3];
    }
    rk[i]     = rk[i - 32] ^ t0;
    rk[i + 1] = rk[i - 31] ^ t1;
    rk[i + 2] = rk[i - 30] ^ t2;
    rk[i + 3] = rk[i - 29] ^ t3;
  }
  return rk;
}

function _xtime(a) { return ((a << 1) ^ ((a & 0x80) ? 0x1b : 0)) & 0xff; }

function _aes256EncryptBlock(rk, inp) {
  const s = new Uint8Array(16);
  for (let i = 0; i < 16; i++) s[i] = inp[i] ^ rk[i];
  for (let r = 1; r <= 14; r++) {
    // SubBytes + ShiftRows
    const b0  = _AES_SBOX[s[0]],  b1  = _AES_SBOX[s[5]],  b2  = _AES_SBOX[s[10]], b3  = _AES_SBOX[s[15]];
    const b4  = _AES_SBOX[s[4]],  b5  = _AES_SBOX[s[9]],  b6  = _AES_SBOX[s[14]], b7  = _AES_SBOX[s[3]];
    const b8  = _AES_SBOX[s[8]],  b9  = _AES_SBOX[s[13]], b10 = _AES_SBOX[s[2]],  b11 = _AES_SBOX[s[7]];
    const b12 = _AES_SBOX[s[12]], b13 = _AES_SBOX[s[1]],  b14 = _AES_SBOX[s[6]],  b15 = _AES_SBOX[s[11]];
    const off = r * 16;
    if (r < 14) {
      // MixColumns + AddRoundKey
      const cols = [[b0, b1, b2, b3], [b4, b5, b6, b7], [b8, b9, b10, b11], [b12, b13, b14, b15]];
      for (let c = 0; c < 4; c++) {
        const [a0, a1, a2, a3] = cols[c];
        const t = a0 ^ a1 ^ a2 ^ a3;
        const ci = c * 4;
        s[ci]     = (a0 ^ t ^ _xtime(a0 ^ a1)) ^ rk[off + ci];
        s[ci + 1] = (a1 ^ t ^ _xtime(a1 ^ a2)) ^ rk[off + ci + 1];
        s[ci + 2] = (a2 ^ t ^ _xtime(a2 ^ a3)) ^ rk[off + ci + 2];
        s[ci + 3] = (a3 ^ t ^ _xtime(a3 ^ a0)) ^ rk[off + ci + 3];
      }
    } else {
      const fin = [b0, b1, b2, b3, b4, b5, b6, b7, b8, b9, b10, b11, b12, b13, b14, b15];
      for (let i = 0; i < 16; i++) s[i] = fin[i] ^ rk[off + i];
    }
  }
  return s;
}

function _gcmMul(X, Y) {
  const Z = new Uint8Array(16);
  const V = new Uint8Array(Y);
  for (let i = 0; i < 128; i++) {
    if ((X[i >> 3] & (0x80 >>> (i & 7))) !== 0) {
      for (let j = 0; j < 16; j++) Z[j] ^= V[j];
    }
    const lsb = V[15] & 1;
    for (let j = 15; j > 0; j--) V[j] = (V[j] >>> 1) | ((V[j - 1] & 1) << 7);
    V[0] >>>= 1;
    if (lsb) V[0] ^= 0xe1;
  }
  return Z;
}

function _ghash(H, aad, ct) {
  let Y = new Uint8Array(16);
  const feed = (buf) => {
    for (let off = 0; off < buf.length; off += 16) {
      const blk = new Uint8Array(16);
      blk.set(buf.subarray(off, Math.min(off + 16, buf.length)), 0);
      for (let j = 0; j < 16; j++) Y[j] ^= blk[j];
      Y = _gcmMul(Y, H);
    }
  };
  if (aad && aad.length) feed(aad);
  if (ct && ct.length) feed(ct);
  const lenBlk = new Uint8Array(16);
  const dv = new DataView(lenBlk.buffer);
  const aadBits = (aad ? aad.length : 0) * 8;
  const ctBits = (ct ? ct.length : 0) * 8;
  dv.setUint32(0, Math.floor(aadBits / 0x100000000), false);
  dv.setUint32(4, aadBits >>> 0, false);
  dv.setUint32(8, Math.floor(ctBits / 0x100000000), false);
  dv.setUint32(12, ctBits >>> 0, false);
  for (let j = 0; j < 16; j++) Y[j] ^= lenBlk[j];
  return _gcmMul(Y, H);
}

function _aes256GcmCtr(rk, iv12, input) {
  const out = new Uint8Array(input.length);
  const ctr = new Uint8Array(16);
  ctr.set(iv12, 0);
  const dv = new DataView(ctr.buffer);
  let counter = 2;
  for (let off = 0; off < input.length; off += 16) {
    dv.setUint32(12, counter >>> 0, false);
    counter = (counter + 1) >>> 0;
    const ks = _aes256EncryptBlock(rk, ctr);
    const end = Math.min(16, input.length - off);
    for (let j = 0; j < end; j++) out[off + j] = input[off + j] ^ ks[j];
  }
  return out;
}

function _aes256GcmEncryptPure(key32, iv12, plaintext, aad) {
  const rk = _aes256ExpandKey(key32);
  const H = _aes256EncryptBlock(rk, new Uint8Array(16));
  const j0 = new Uint8Array(16);
  j0.set(iv12, 0); j0[15] = 1;
  const s0 = _aes256EncryptBlock(rk, j0);
  const ct = _aes256GcmCtr(rk, iv12, plaintext);
  const tag = _ghash(H, aad, ct);
  for (let i = 0; i < 16; i++) tag[i] ^= s0[i];
  const res = new Uint8Array(ct.length + 16);
  res.set(ct, 0);
  res.set(tag, ct.length);
  return res;
}

function _aes256GcmDecryptPure(key32, iv12, ctWithTag, aad) {
  if (ctWithTag.length < 16) throw new Error("密文长度不合法");
  const ct = ctWithTag.subarray(0, ctWithTag.length - 16);
  const recvTag = ctWithTag.subarray(ctWithTag.length - 16);
  const rk = _aes256ExpandKey(key32);
  const H = _aes256EncryptBlock(rk, new Uint8Array(16));
  const j0 = new Uint8Array(16);
  j0.set(iv12, 0); j0[15] = 1;
  const s0 = _aes256EncryptBlock(rk, j0);
  const calcTag = _ghash(H, aad, ct);
  let diff = 0;
  for (let i = 0; i < 16; i++) diff |= (calcTag[i] ^ s0[i]) ^ recvTag[i];
  if (diff !== 0) {
    const err = new Error("解密认证失败：密码错误或密文已损坏");
    err.code = "AUTH_FAILED";
    throw err;
  }
  return _aes256GcmCtr(rk, iv12, ct);
}

function _hasWebCryptoSubtle() {
  return typeof crypto !== "undefined" && !!crypto.subtle && typeof crypto.subtle.importKey === "function";
}

function sgCryptoEngineName() {
  return _hasWebCryptoSubtle() ? "WebCrypto AES-256-GCM" : "PureJS AES-256-GCM";
}

async function sgAesGcmEncrypt(password, salt, iv12, iterations, plaintext, aad, forcePure = false) {
  const passBytes = new TextEncoder().encode(String(password || ""));
  if (!forcePure && _hasWebCryptoSubtle()) {
    try {
      const baseKey = await crypto.subtle.importKey("raw", passBytes, "PBKDF2", false, ["deriveKey"]);
      const aesKey = await crypto.subtle.deriveKey(
        { name: "PBKDF2", salt, iterations, hash: "SHA-256" },
        baseKey,
        { name: "AES-GCM", length: 256 },
        false,
        ["encrypt"]
      );
      const buf = await crypto.subtle.encrypt(
        { name: "AES-GCM", iv: iv12, additionalData: aad, tagLength: 128 },
        aesKey,
        plaintext
      );
      return new Uint8Array(buf);
    } catch (_) {
      // Fallback to PureJS below
    }
  }
  const key32 = _pbkdf2Sha256Pure(passBytes, salt, iterations, 32);
  return _aes256GcmEncryptPure(key32, iv12, plaintext, aad);
}

async function sgAesGcmDecrypt(password, salt, iv12, iterations, ctWithTag, aad, forcePure = false) {
  const passBytes = new TextEncoder().encode(String(password || ""));
  if (!forcePure && _hasWebCryptoSubtle()) {
    try {
      const baseKey = await crypto.subtle.importKey("raw", passBytes, "PBKDF2", false, ["deriveKey"]);
      const aesKey = await crypto.subtle.deriveKey(
        { name: "PBKDF2", salt, iterations, hash: "SHA-256" },
        baseKey,
        { name: "AES-GCM", length: 256 },
        false,
        ["decrypt"]
      );
      const buf = await crypto.subtle.decrypt(
        { name: "AES-GCM", iv: iv12, additionalData: aad, tagLength: 128 },
        aesKey,
        ctWithTag
      );
      return new Uint8Array(buf);
    } catch (e) {
      if (e && (e.name === "OperationError" || e.name === "InvalidAccessError")) {
        const err = new Error("解密认证失败：密码错误或密文已损坏");
        err.code = "AUTH_FAILED";
        throw err;
      }
      // Other environment error -> fallback to PureJS
    }
  }
  const key32 = _pbkdf2Sha256Pure(passBytes, salt, iterations, 32);
  return _aes256GcmDecryptPure(key32, iv12, ctWithTag, aad);
}

// ===================== SGBOX v1 Envelope (Pack & Unpack) =====================
async function sgboxPack({ bytes, name, kind = "file", autoGzip = true, encrypt = false, password = "" }) {
  const rawBytes = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes || 0);
  const safeName = sanitizeTargetFilename(name || (kind === "text" ? "message.txt" : "sg_file.bin"));
  const sha256 = sha256Hex(rawBytes);

  let payload = rawBytes;
  let usedGzip = false;
  if (autoGzip && rawBytes.length >= 48 && typeof CompressionStream !== "undefined") {
    const gz = await gzipBytes(rawBytes);
    if (gz && gz.length < rawBytes.length * 0.95) {
      payload = gz;
      usedGzip = true;
    }
  }

  const metaBytes = new TextEncoder().encode(JSON.stringify({
    name: safeName,
    size: rawBytes.length,
    sha256,
    kind: kind === "text" ? "text" : "file"
  }));
  if (metaBytes.length > 65535) throw new Error("元数据过长");

  const inner = new Uint8Array(2 + metaBytes.length + payload.length);
  inner[0] = (metaBytes.length >> 8) & 0xff;
  inner[1] = metaBytes.length & 0xff;
  inner.set(metaBytes, 2);
  inner.set(payload, 2 + metaBytes.length);

  let flags = 0;
  if (encrypt) flags |= 0x01;
  if (usedGzip) flags |= 0x02;
  if (kind === "text") flags |= 0x04;

  let packet;
  if (encrypt) {
    if (!password || !String(password).length) throw new Error("已勾选加密，请先填写加密密码");
    const salt = _randomBytes(16);
    const iv = _randomBytes(12);
    const header = new Uint8Array(37);
    header[0] = 0x53; header[1] = 0x47; header[2] = 0x42; header[3] = 0x31; // "SGB1"
    header[4] = flags;
    new DataView(header.buffer).setUint32(5, SGBOX_PBKDF2_ITERS, false);
    header.set(salt, 9);
    header.set(iv, 25);
    const ct = await sgAesGcmEncrypt(password, salt, iv, SGBOX_PBKDF2_ITERS, inner, header);
    packet = new Uint8Array(header.length + ct.length);
    packet.set(header, 0);
    packet.set(ct, header.length);
  } else {
    packet = new Uint8Array(5 + inner.length);
    packet[0] = 0x53; packet[1] = 0x47; packet[2] = 0x42; packet[3] = 0x31; // "SGB1"
    packet[4] = flags;
    packet.set(inner, 5);
  }

  const b64 = normalizeBase64(bytesToBase64(packet), 76);
  const text = SGBOX_BEGIN + "\n" + b64 + "\n" + SGBOX_END + "\n";
  return {
    text,
    b64,
    packetBytes: packet.length,
    rawSize: rawBytes.length,
    gzipped: usedGzip,
    encrypted: !!encrypt,
    sha256,
    name: safeName
  };
}

function sgboxDetect(rawText) {
  const s = String(rawText || "");
  const beginIdx = s.indexOf(SGBOX_BEGIN);
  if (beginIdx >= 0) {
    const endIdx = s.indexOf(SGBOX_END, beginIdx + SGBOX_BEGIN.length);
    if (endIdx < 0) {
      return { type: "sgbox", complete: false };
    }
    const body = s.slice(beginIdx + SGBOX_BEGIN.length, endIdx).replace(/[^A-Za-z0-9+/=]/g, "");
    let encrypted = false, gzipped = false, isText = false, validHeader = false;
    try {
      const probe = base64ToBytes(body.slice(0, 12));
      if (probe.length >= 5 && probe[0] === 0x53 && probe[1] === 0x47 && probe[2] === 0x42 && probe[3] === 0x31) {
        validHeader = true;
        encrypted = !!(probe[4] & 0x01);
        gzipped = !!(probe[4] & 0x02);
        isText = !!(probe[4] & 0x04);
      }
    } catch (_) {}
    return { type: "sgbox", complete: true, validHeader, encrypted, gzipped, isText, b64: body };
  }

  const sepIdx = s.indexOf("--------------------------------");
  if (sepIdx >= 0 && /FILE_NAME\s*=/.test(s.slice(0, sepIdx))) {
    const head = s.slice(0, sepIdx);
    const mName = head.match(/FILE_NAME\s*=\s*(.+)/);
    const mSize = head.match(/FILE_SIZE\s*=\s*(\d+)/);
    const mSha = head.match(/SHA256\s*=\s*([0-9a-fA-F]{64})/);
    const afterSep = s.indexOf("\n", sepIdx);
    const body = (afterSep >= 0 ? s.slice(afterSep + 1) : s.slice(sepIdx + 32)).replace(/[^A-Za-z0-9+/=]/g, "");
    return {
      type: "transfer_txt",
      complete: body.length > 0,
      name: mName ? sanitizeTargetFilename(mName[1].trim()) : "sg_file.bin",
      size: mSize ? Number(mSize[1]) : 0,
      sha256: mSha ? mSha[1].toLowerCase() : "",
      b64: body
    };
  }

  const cleaned = s.replace(/[^A-Za-z0-9+/=]/g, "");
  return { type: "raw_b64", complete: cleaned.length >= 4, b64: cleaned };
}

function _looksLikeUtf8Text(bytes) {
  if (!bytes || !bytes.length) return true;
  let bad = 0;
  const sample = Math.min(bytes.length, 4096);
  for (let i = 0; i < sample; i++) {
    const b = bytes[i];
    if (b === 0) return false;
    if (b < 0x09 || (b > 0x0d && b < 0x20 && b !== 0x1b)) bad++;
  }
  return bad / sample < 0.02;
}

async function sgboxUnpack(rawText, password = "") {
  const det = sgboxDetect(rawText);
  if (!det.complete) throw new Error("内容尚未接收完整（未检测到结束标记 " + SGBOX_END + "）");

  if (det.type === "sgbox") {
    const packet = base64ToBytes(det.b64);
    if (packet.length < 7 || packet[0] !== 0x53 || packet[1] !== 0x47 || packet[2] !== 0x42 || packet[3] !== 0x31) {
      throw new Error("无效的 SGBOX 数据头（可能存在漏字或字符错位）");
    }
    const flags = packet[4];
    const encrypted = !!(flags & 0x01);
    const gzipped = !!(flags & 0x02);
    const isTextFlag = !!(flags & 0x04);

    let inner;
    if (encrypted) {
      if (!password || !String(password).length) {
        const err = new Error("该内容已使用 AES-256-GCM 加密，请输入解密密码");
        err.code = "NEED_PASSWORD";
        throw err;
      }
      if (packet.length < 37 + 16) throw new Error("加密数据包长度不完整");
      const header = packet.subarray(0, 37);
      const iters = new DataView(packet.buffer, packet.byteOffset + 5, 4).getUint32(0, false);
      if (iters < 1000 || iters > 1000000) throw new Error("异常的密钥派生迭代参数：" + iters);
      const salt = packet.subarray(9, 25);
      const iv = packet.subarray(25, 37);
      const ct = packet.subarray(37);
      inner = await sgAesGcmDecrypt(password, salt, iv, iters, ct, header);
    } else {
      inner = packet.subarray(5);
    }

    if (inner.length < 2) throw new Error("SGBOX 内部帧损坏");
    const metaLen = (inner[0] << 8) | inner[1];
    if (inner.length < 2 + metaLen) throw new Error("SGBOX 元数据长度越界");
    const meta = JSON.parse(new TextDecoder().decode(inner.subarray(2, 2 + metaLen)));
    let payload = inner.subarray(2 + metaLen);
    let gunzipped = false;
    if (gzipped) {
      const dec = await gunzipBytes(payload);
      if (!dec) throw new Error("当前浏览器不支持 DecompressionStream(gzip)，无法自动解压");
      payload = dec;
      gunzipped = true;
    }

    const calcSha = sha256Hex(payload);
    const expectSha = String(meta.sha256 || "").toLowerCase();
    const shaOk = !expectSha || calcSha === expectSha;
    const kind = meta.kind === "text" || isTextFlag ? "text" : "file";
    const textPreview = (kind === "text" || _looksLikeUtf8Text(payload))
      ? new TextDecoder("utf-8", { fatal: false }).decode(payload)
      : null;

    return {
      format: "sgbox",
      name: sanitizeTargetFilename(meta.name || (kind === "text" ? "message.txt" : "sg_file.bin")),
      kind,
      bytes: payload,
      size: payload.length,
      expectedSize: Number(meta.size || payload.length),
      sha256: calcSha,
      expectedSha256: expectSha,
      shaOk,
      encrypted,
      gzipped: gunzipped,
      textPreview
    };
  }

  // Legacy transfer_txt or plain Base64
  let payload = base64ToBytes(det.b64);
  let gunzipped = false;
  if (payload.length >= 18 && payload[0] === 0x1f && payload[1] === 0x8b && payload[2] === 0x08) {
    const dec = await gunzipBytes(payload);
    if (dec) { payload = dec; gunzipped = true; }
  }
  const calcSha = sha256Hex(payload);
  const expectSha = det.type === "transfer_txt" ? (det.sha256 || "") : "";
  const shaOk = !expectSha || calcSha === expectSha;
  const isText = _looksLikeUtf8Text(payload);
  return {
    format: det.type,
    name: det.type === "transfer_txt" ? det.name : (isText ? "decoded.txt" : "decoded.bin"),
    kind: isText ? "text" : "file",
    bytes: payload,
    size: payload.length,
    expectedSize: det.type === "transfer_txt" && det.size ? det.size : payload.length,
    sha256: calcSha,
    expectedSha256: expectSha,
    shaOk,
    encrypted: false,
    gzipped: gunzipped,
    textPreview: isText ? new TextDecoder("utf-8", { fatal: false }).decode(payload) : null
  };
}
