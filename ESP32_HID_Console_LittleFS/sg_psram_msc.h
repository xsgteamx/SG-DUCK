#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include "USBMSC.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// ===================== PSRAM 瞬时虚拟 U 盘（FAT16 内存盘，断电/一键即焚） =====================
// 4 MB = 8192 扇区 × 512 B；每簇 1 扇区 (512 B)，共 8119 可用簇（>= 4085，严格符合标准 FAT16）
// Windows / macOS / Linux 原生免驱识别 FAT16，按需热挂载/弹出/覆写清零

static const uint16_t SG_MSC_SECTOR_SIZE = 512;
static const uint32_t SG_MSC_SECTORS_PER_CLUSTER = 1;
static const uint32_t SG_MSC_CLUSTER_BYTES = SG_MSC_SECTOR_SIZE * SG_MSC_SECTORS_PER_CLUSTER; // 512 B
static const uint32_t SG_MSC_TOTAL_SECTORS = 8192; // 4 MB
static const uint32_t SG_MSC_TOTAL_BYTES = SG_MSC_TOTAL_SECTORS * SG_MSC_SECTOR_SIZE;
static const uint16_t SG_MSC_RESERVED_SECTORS = 1;
static const uint8_t  SG_MSC_NUM_FATS = 2;
static const uint16_t SG_MSC_ROOT_ENTRIES = 128; // 8 扇区
static const uint16_t SG_MSC_ROOT_DIR_SECTORS = (SG_MSC_ROOT_ENTRIES * 32) / SG_MSC_SECTOR_SIZE; // 8
static const uint16_t SG_MSC_SECTORS_PER_FAT = 32; // 32 * 512 / 2 = 8192 簇项（覆盖 0..8120）
static const uint32_t SG_MSC_FAT1_START = SG_MSC_RESERVED_SECTORS;                                        // 1
static const uint32_t SG_MSC_FAT2_START = SG_MSC_FAT1_START + SG_MSC_SECTORS_PER_FAT;                     // 33
static const uint32_t SG_MSC_ROOT_START = SG_MSC_FAT2_START + SG_MSC_SECTORS_PER_FAT;                     // 65
static const uint32_t SG_MSC_DATA_START = SG_MSC_ROOT_START + SG_MSC_ROOT_DIR_SECTORS;                    // 73
static const uint32_t SG_MSC_TOTAL_CLUSTERS = (SG_MSC_TOTAL_SECTORS - SG_MSC_DATA_START) / SG_MSC_SECTORS_PER_CLUSTER; // 8119

static USBMSC sgUsbMsc;
static SemaphoreHandle_t sgMscMutex = nullptr;
static bool sgMscUsbRegistered = false;
static uint8_t* sgMscDiskBuf = nullptr;
static bool sgMscFormatted = false;
static volatile bool sgMscMounted = false;
static bool sgMscWritable = false;

static inline bool sgMscLock(TickType_t timeout = portMAX_DELAY) {
  if (!sgMscMutex) {
    sgMscMutex = xSemaphoreCreateRecursiveMutex();
    if (!sgMscMutex) return false;
  }
  return xSemaphoreTakeRecursive(sgMscMutex, timeout) == pdTRUE;
}

static inline void sgMscUnlock() {
  if (sgMscMutex) {
    xSemaphoreGiveRecursive(sgMscMutex);
  }
}

// 流式上传状态（直接写入 FAT16 空闲簇，零额外 PSRAM 缓冲）
static const size_t SG_MSC_UPLOAD_MAX_BYTES = 3900 * 1024;
static bool sgMscStreamActive = false;
static char sgMscStreamName83[11];
static uint16_t sgMscStreamFirstCluster = 0;
static uint16_t sgMscStreamCurCluster = 0;
static uint16_t sgMscStreamClusterOff = 0;
static uint16_t sgMscStreamScanCursor = 2;
static size_t sgMscStreamLen = 0;
static String sgMscUploadName = "";
static bool sgMscUploadOk = false;
static String sgMscUploadErr = "";

static bool sgMscIsMountedWritable() {
  bool mw = false;
  if (sgMscLock()) {
    mw = (sgMscMounted && sgMscWritable);
    sgMscUnlock();
  }
  return mw;
}

static inline void sgWr16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFF);
  p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static inline void sgWr32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFF);
  p[1] = (uint8_t)((v >> 8) & 0xFF);
  p[2] = (uint8_t)((v >> 16) & 0xFF);
  p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static inline uint16_t sgRd16(const uint8_t* p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t sgRd32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint16_t sgMscFatGet(uint16_t cluster) {
  if (!sgMscDiskBuf || cluster >= SG_MSC_TOTAL_CLUSTERS + 2) return 0xFFFF;
  return sgRd16(sgMscDiskBuf + SG_MSC_FAT1_START * SG_MSC_SECTOR_SIZE + (size_t)cluster * 2);
}

static inline void sgMscFatSet(uint16_t cluster, uint16_t val) {
  if (!sgMscDiskBuf || cluster >= SG_MSC_TOTAL_CLUSTERS + 2) return;
  sgWr16(sgMscDiskBuf + SG_MSC_FAT1_START * SG_MSC_SECTOR_SIZE + (size_t)cluster * 2, val);
  sgWr16(sgMscDiskBuf + SG_MSC_FAT2_START * SG_MSC_SECTOR_SIZE + (size_t)cluster * 2, val);
}

static inline uint8_t* sgMscClusterPtr(uint16_t cluster) {
  uint32_t sector = SG_MSC_DATA_START + (uint32_t)(cluster - 2) * SG_MSC_SECTORS_PER_CLUSTER;
  return sgMscDiskBuf + (size_t)sector * SG_MSC_SECTOR_SIZE;
}

static void sgMscTo83Name(const String& raw, char out11[11], bool* outUsedFallback = nullptr) {
  if (outUsedFallback) *outUsedFallback = false;
  memset(out11, ' ', 11);
  String name = raw;
  int slash = name.lastIndexOf('/');
  if (slash >= 0) name = name.substring(slash + 1);
  slash = name.lastIndexOf('\\');
  if (slash >= 0) name = name.substring(slash + 1);
  name.trim();
  if (!name.length()) {
    name = "FILE.BIN";
    if (outUsedFallback) *outUsedFallback = true;
  }

  int dot = name.lastIndexOf('.');
  String base = (dot > 0) ? name.substring(0, dot) : name;
  String ext = (dot > 0) ? name.substring(dot + 1) : "";

  int bi = 0;
  for (size_t i = 0; i < base.length() && bi < 8; i++) {
    char c = base[i];
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '~' || c == '$') {
      out11[bi++] = c;
    }
  }
  if (bi == 0) {
    memcpy(out11, "FILE", 4);
    if (outUsedFallback) *outUsedFallback = true;
  }
  int ei = 0;
  for (size_t i = 0; i < ext.length() && ei < 3; i++) {
    char c = ext[i];
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '~' || c == '$') {
      out11[8 + ei++] = c;
    }
  }
}

static String sgMscFrom83Name(const uint8_t entry[32]) {
  String base = "";
  for (int i = 0; i < 8; i++) {
    char c = (char)entry[i];
    if (c != ' ') base += c;
  }
  String ext = "";
  for (int i = 8; i < 11; i++) {
    char c = (char)entry[i];
    if (c != ' ') ext += c;
  }
  return ext.length() ? (base + "." + ext) : base;
}

static bool sgMscFormatFat16() {
  if (!sgMscLock()) return false;
  if (!sgMscDiskBuf) {
    if (!psramFound()) {
      sgMscUnlock();
      return false;
    }
    sgMscDiskBuf = (uint8_t*)ps_malloc(SG_MSC_TOTAL_BYTES);
    if (!sgMscDiskBuf) {
      sgMscUnlock();
      return false;
    }
  }
  memset(sgMscDiskBuf, 0, SG_MSC_TOTAL_BYTES);

  // FAT16 Boot Sector (BPB)
  uint8_t* bs = sgMscDiskBuf;
  bs[0] = 0xEB; bs[1] = 0x3C; bs[2] = 0x90;
  memcpy(bs + 3, "MSDOS5.0", 8);
  sgWr16(bs + 11, SG_MSC_SECTOR_SIZE);
  bs[13] = (uint8_t)SG_MSC_SECTORS_PER_CLUSTER;
  sgWr16(bs + 14, SG_MSC_RESERVED_SECTORS);
  bs[16] = SG_MSC_NUM_FATS;
  sgWr16(bs + 17, SG_MSC_ROOT_ENTRIES);
  sgWr16(bs + 19, (uint16_t)SG_MSC_TOTAL_SECTORS);
  bs[21] = 0xF8; // Media descriptor
  sgWr16(bs + 22, SG_MSC_SECTORS_PER_FAT);
  sgWr16(bs + 24, 32); // Sectors per track
  sgWr16(bs + 26, 64); // Heads
  sgWr32(bs + 28, 0);  // Hidden sectors
  sgWr32(bs + 32, 0);  // Total sectors 32-bit
  bs[36] = 0x80;       // Drive number
  bs[38] = 0x29;       // Extended boot sig
  sgWr32(bs + 39, 0x5347444B); // Volume ID "SGDK"
  memcpy(bs + 43, "SG_DUCK    ", 11);
  memcpy(bs + 54, "FAT16   ", 8);
  bs[510] = 0x55;
  bs[511] = 0xAA;

  // FAT1 & FAT2 保留簇 0, 1
  sgMscFatSet(0, 0xFFF8);
  sgMscFatSet(1, 0xFFFF);

  // 根目录第 0 项：卷标 SG_DUCK
  uint8_t* root = sgMscDiskBuf + SG_MSC_ROOT_START * SG_MSC_SECTOR_SIZE;
  memcpy(root, "SG_DUCK    ", 11);
  root[11] = 0x08; // Volume Label

  sgMscFormatted = true;
  sgMscUnlock();
  return true;
}

static uint32_t sgMscCountChain(uint16_t firstCluster) {
  uint32_t count = 0;
  uint16_t cur = firstCluster;
  while (cur >= 2 && cur < SG_MSC_TOTAL_CLUSTERS + 2 && count < SG_MSC_TOTAL_CLUSTERS) {
    count++;
    uint16_t next = sgMscFatGet(cur);
    if (next >= 0xFFF8 || next == 0) break;
    cur = next;
  }
  return count;
}

static void sgMscFreeChain(uint16_t firstCluster) {
  uint16_t cur = firstCluster;
  uint32_t guard = 0;
  while (cur >= 2 && cur < SG_MSC_TOTAL_CLUSTERS + 2 && guard++ < SG_MSC_TOTAL_CLUSTERS) {
    uint16_t next = sgMscFatGet(cur);
    sgMscFatSet(cur, 0x0000);
    if (next >= 0xFFF8 || next == 0) break;
    cur = next;
  }
}

static void sgMscClearPrecedingLfn(uint8_t* root, uint16_t slotIndex) {
  if (!root || slotIndex == 0) return;
  for (int j = (int)slotIndex - 1; j >= 0; j--) {
    uint8_t* lfn = root + (size_t)j * 32;
    if (lfn[11] != 0x0F || lfn[0] == 0xE5) break;
    uint8_t seq = lfn[0];
    lfn[0] = 0xE5;
    if (seq & 0x40) break;
  }
}

static int16_t sgMscFindRootSlot(const uint8_t* root, const String& rawName) {
  if (!root) return -1;
  String cleanName = rawName;
  cleanName.trim();
  if (!cleanName.length()) return -1;

  // Pass 1: 严格忽略大小写精确匹配 8.3 文件名，避免有损归一化撞名
  for (uint16_t i = 0; i < SG_MSC_ROOT_ENTRIES; i++) {
    const uint8_t* e = root + (size_t)i * 32;
    if (e[0] == 0x00) break;
    if (e[0] == 0xE5 || (e[11] & 0x18) || e[11] == 0x0F) continue;
    if (sgMscFrom83Name(e).equalsIgnoreCase(cleanName)) {
      return (int16_t)i;
    }
  }

  // Pass 2: Pass 1 未命中时仅在未触发 "FILE" 兜底的情况下尝试 8.3 归一化匹配
  char name83[11];
  bool usedFallback = false;
  sgMscTo83Name(cleanName, name83, &usedFallback);
  if (usedFallback) return -1;

  for (uint16_t i = 0; i < SG_MSC_ROOT_ENTRIES; i++) {
    const uint8_t* e = root + (size_t)i * 32;
    if (e[0] == 0x00) break;
    if (e[0] == 0xE5 || (e[11] & 0x18) || e[11] == 0x0F) continue;
    if (memcmp(e, name83, 11) == 0) {
      return (int16_t)i;
    }
  }
  return -1;
}

static void sgMscWriteDirEntry(uint8_t* slot, const char name83[11], uint16_t firstCluster, uint32_t len) {
  memset(slot, 0, 32);
  memcpy(slot, name83, 11);
  slot[11] = 0x20; // Archive
  // 写入固定合法时间戳 (2026-12-13 12:00:00)
  uint16_t fatTime = (12 << 11) | (0 << 5);
  uint16_t fatDate = ((2026 - 1980) << 9) | (12 << 5) | 13;
  sgWr16(slot + 14, fatTime);
  sgWr16(slot + 16, fatDate);
  sgWr16(slot + 22, fatTime);
  sgWr16(slot + 24, fatDate);
  sgWr16(slot + 26, firstCluster);
  sgWr32(slot + 28, len);
}

static void sgMscStreamResetStateLocked() {
  sgMscStreamActive = false;
  memset(sgMscStreamName83, ' ', sizeof(sgMscStreamName83));
  sgMscStreamFirstCluster = 0;
  sgMscStreamCurCluster = 0;
  sgMscStreamClusterOff = 0;
  sgMscStreamScanCursor = 2;
  sgMscStreamLen = 0;
}

static void sgMscStreamAbort() {
  if (!sgMscLock()) return;
  if (sgMscStreamActive) {
    if (sgMscDiskBuf && sgMscFormatted && sgMscStreamFirstCluster >= 2) {
      sgMscFreeChain(sgMscStreamFirstCluster);
    }
    sgMscStreamResetStateLocked();
  }
  sgMscUnlock();
}

static bool sgMscStreamBegin(const String& rawName, String* outErr = nullptr) {
  if (outErr) *outErr = "";
  if (!sgMscLock()) {
    if (outErr) *outErr = "msc_busy";
    return false;
  }
  if (sgMscStreamActive) {
    sgMscStreamAbort();
  }
  if (sgMscMounted && sgMscWritable) {
    if (outErr) *outErr = "msc_mounted_writable_eject_first";
    sgMscUnlock();
    return false;
  }
  if (!sgMscFormatted && !sgMscFormatFat16()) {
    if (outErr) *outErr = "psram_oom";
    sgMscUnlock();
    return false;
  }

  char name83[11];
  sgMscTo83Name(rawName, name83);

  uint8_t* root = sgMscDiskBuf + SG_MSC_ROOT_START * SG_MSC_SECTOR_SIZE;
  bool hasSlot = false;
  for (uint16_t i = 0; i < SG_MSC_ROOT_ENTRIES; i++) {
    uint8_t* e = root + (size_t)i * 32;
    if (e[0] == 0x00 || e[0] == 0xE5) {
      hasSlot = true;
      break;
    }
    if (e[11] & 0x18) continue;
    if (memcmp(e, name83, 11) == 0) {
      hasSlot = true;
      break;
    }
  }
  if (!hasSlot) {
    if (outErr) *outErr = "root_dir_full";
    sgMscUnlock();
    return false;
  }

  sgMscStreamResetStateLocked();
  memcpy(sgMscStreamName83, name83, 11);
  sgMscStreamActive = true;
  sgMscUnlock();
  return true;
}

static bool sgMscStreamWrite(const uint8_t* data, size_t len, String* outErr = nullptr) {
  if (outErr) *outErr = "";
  if (len == 0) return true;
  if (!data || !sgMscLock()) {
    if (outErr) *outErr = "msc_busy";
    return false;
  }
  if (!sgMscStreamActive || !sgMscDiskBuf || !sgMscFormatted) {
    if (outErr) *outErr = "stream_not_active";
    sgMscUnlock();
    return false;
  }
  if (sgMscMounted && sgMscWritable) {
    sgMscStreamAbort();
    if (outErr) *outErr = "msc_mounted_writable_eject_first";
    sgMscUnlock();
    return false;
  }
  if (sgMscStreamLen + len > SG_MSC_UPLOAD_MAX_BYTES) {
    sgMscStreamAbort();
    if (outErr) *outErr = "file_too_large";
    sgMscUnlock();
    return false;
  }

  size_t offset = 0;
  while (offset < len) {
    if (sgMscStreamCurCluster == 0 || sgMscStreamClusterOff >= SG_MSC_CLUSTER_BYTES) {
      uint16_t nextC = 0;
      for (; sgMscStreamScanCursor < SG_MSC_TOTAL_CLUSTERS + 2; sgMscStreamScanCursor++) {
        if (sgMscFatGet(sgMscStreamScanCursor) == 0) {
          nextC = sgMscStreamScanCursor++;
          break;
        }
      }
      if (nextC == 0) {
        sgMscStreamAbort();
        if (outErr) *outErr = "fat16_disk_full";
        sgMscUnlock();
        return false;
      }
      if (sgMscStreamFirstCluster == 0) sgMscStreamFirstCluster = nextC;
      if (sgMscStreamCurCluster != 0) sgMscFatSet(sgMscStreamCurCluster, nextC);
      sgMscFatSet(nextC, 0xFFFF);
      memset(sgMscClusterPtr(nextC), 0, SG_MSC_CLUSTER_BYTES);
      sgMscStreamCurCluster = nextC;
      sgMscStreamClusterOff = 0;
    }
    size_t space = SG_MSC_CLUSTER_BYTES - sgMscStreamClusterOff;
    size_t chunk = (len - offset < space) ? (len - offset) : space;
    memcpy(sgMscClusterPtr(sgMscStreamCurCluster) + sgMscStreamClusterOff, data + offset, chunk);
    sgMscStreamClusterOff += (uint16_t)chunk;
    sgMscStreamLen += chunk;
    offset += chunk;
  }

  sgMscUnlock();
  return true;
}

static bool sgMscStreamCommit(String* outSavedName = nullptr, String* outErr = nullptr) {
  if (outErr) *outErr = "";
  if (!sgMscLock()) {
    if (outErr) *outErr = "msc_busy";
    return false;
  }
  if (!sgMscStreamActive || !sgMscDiskBuf || !sgMscFormatted) {
    if (outErr) *outErr = "stream_not_active";
    sgMscUnlock();
    return false;
  }
  if (sgMscMounted && sgMscWritable) {
    sgMscStreamAbort();
    if (outErr) *outErr = "msc_mounted_writable_eject_first";
    sgMscUnlock();
    return false;
  }

  uint8_t* root = sgMscDiskBuf + SG_MSC_ROOT_START * SG_MSC_SECTOR_SIZE;
  uint8_t* existingSlot = nullptr;
  uint16_t existingSlotIdx = 0;
  uint8_t* freeSlot = nullptr;
  for (uint16_t i = 0; i < SG_MSC_ROOT_ENTRIES; i++) {
    uint8_t* e = root + (size_t)i * 32;
    if (e[0] == 0x00) {
      if (!freeSlot) freeSlot = e;
      break;
    }
    if (e[0] == 0xE5) {
      if (!freeSlot) freeSlot = e;
      continue;
    }
    if (e[11] & 0x18) continue;
    if (!existingSlot && memcmp(e, sgMscStreamName83, 11) == 0) {
      existingSlot = e;
      existingSlotIdx = i;
    }
  }
  uint8_t* slot = existingSlot ? existingSlot : freeSlot;
  if (!slot) {
    sgMscStreamAbort();
    if (outErr) *outErr = "root_dir_full";
    sgMscUnlock();
    return false;
  }

  if (existingSlot) {
    sgMscFreeChain(sgRd16(existingSlot + 26));
    sgMscClearPrecedingLfn(root, existingSlotIdx);
    existingSlot[0] = 0xE5;
  }

  sgMscWriteDirEntry(slot, sgMscStreamName83, sgMscStreamFirstCluster, (uint32_t)sgMscStreamLen);
  if (outSavedName) *outSavedName = sgMscFrom83Name(slot);
  sgMscStreamResetStateLocked();
  sgMscUnlock();
  return true;
}

static bool sgMscDeleteFile(const String& name) {
  if (!sgMscLock()) return false;
  if (!sgMscDiskBuf || !sgMscFormatted || (sgMscMounted && sgMscWritable)) {
    sgMscUnlock();
    return false;
  }
  uint8_t* root = sgMscDiskBuf + SG_MSC_ROOT_START * SG_MSC_SECTOR_SIZE;
  int16_t slotIdx = sgMscFindRootSlot(root, name);
  if (slotIdx < 0) {
    sgMscUnlock();
    return false;
  }
  uint8_t* e = root + (size_t)slotIdx * 32;
  uint16_t firstCluster = sgRd16(e + 26);
  sgMscFreeChain(firstCluster);
  sgMscClearPrecedingLfn(root, (uint16_t)slotIdx);
  e[0] = 0xE5;
  sgMscUnlock();
  return true;
}

static bool sgMscPutFile(const String& rawName, const uint8_t* data, size_t len, String* outSavedName = nullptr) {
  if (!sgMscLock()) return false;
  if (sgMscMounted && sgMscWritable) {
    sgMscUnlock();
    return false;
  }
  if (!sgMscFormatted && !sgMscFormatFat16()) {
    sgMscUnlock();
    return false;
  }
  char name83[11];
  sgMscTo83Name(rawName, name83);

  // 先检查同名旧文件与空闲根目录项，确认空间与槽位足够后再删除旧文件（避免覆盖失败丢数据）
  uint8_t* root = sgMscDiskBuf + SG_MSC_ROOT_START * SG_MSC_SECTOR_SIZE;
  uint8_t* existingSlot = nullptr;
  uint16_t existingSlotIdx = 0;
  uint8_t* freeSlot = nullptr;
  for (uint16_t i = 0; i < SG_MSC_ROOT_ENTRIES; i++) {
    uint8_t* e = root + i * 32;
    if (e[0] == 0x00) {
      if (!freeSlot) freeSlot = e;
      break;
    }
    if (e[0] == 0xE5) {
      if (!freeSlot) freeSlot = e;
      continue;
    }
    if (e[11] & 0x18) continue;
    if (!existingSlot && memcmp(e, name83, 11) == 0) {
      existingSlot = e;
      existingSlotIdx = i;
    }
  }
  uint8_t* slot = existingSlot ? existingSlot : freeSlot;
  if (!slot) {
    sgMscUnlock();
    return false;
  }

  uint32_t needClusters = (len == 0) ? 0 : (uint32_t)((len + SG_MSC_CLUSTER_BYTES - 1) / SG_MSC_CLUSTER_BYTES);
  uint32_t reclaimClusters = existingSlot ? sgMscCountChain(sgRd16(existingSlot + 26)) : 0;

  if (needClusters > 0) {
    uint32_t freeCount = 0;
    for (uint16_t c = 2; c < SG_MSC_TOTAL_CLUSTERS + 2; c++) {
      if (sgMscFatGet(c) == 0) {
        freeCount++;
        if (freeCount + reclaimClusters >= needClusters) break;
      }
    }
    if (freeCount + reclaimClusters < needClusters) {
      sgMscUnlock();
      return false;
    }
  }

  if (existingSlot) {
    sgMscFreeChain(sgRd16(existingSlot + 26));
    sgMscClearPrecedingLfn(root, existingSlotIdx);
    existingSlot[0] = 0xE5;
  }

  uint16_t firstCluster = 0;
  uint16_t prevCluster = 0;
  size_t offset = 0;

  if (needClusters > 0) {
    uint32_t allocated = 0;
    for (uint16_t c = 2; c < SG_MSC_TOTAL_CLUSTERS + 2 && allocated < needClusters; c++) {
      if (sgMscFatGet(c) != 0) continue;
      if (firstCluster == 0) firstCluster = c;
      if (prevCluster != 0) sgMscFatSet(prevCluster, c);
      sgMscFatSet(c, 0xFFFF);

      uint8_t* dst = sgMscClusterPtr(c);
      memset(dst, 0, SG_MSC_CLUSTER_BYTES);
      size_t chunk = len - offset;
      if (chunk > SG_MSC_CLUSTER_BYTES) chunk = SG_MSC_CLUSTER_BYTES;
      if (chunk > 0 && data) {
        memcpy(dst, data + offset, chunk);
        offset += chunk;
      }
      prevCluster = c;
      allocated++;
    }
  }

  sgMscWriteDirEntry(slot, name83, firstCluster, (uint32_t)len);

  if (outSavedName) *outSavedName = sgMscFrom83Name(slot);
  sgMscUnlock();
  return true;
}

struct SgMscFileMeta {
  String name83;
  uint32_t size = 0;
  uint16_t firstCluster = 0;
};

static bool sgMscFindFileMeta(const String& rawName, SgMscFileMeta* outMeta) {
  if (!outMeta || !sgMscLock()) return false;
  if (!sgMscDiskBuf || !sgMscFormatted) {
    sgMscUnlock();
    return false;
  }
  uint8_t* root = sgMscDiskBuf + SG_MSC_ROOT_START * SG_MSC_SECTOR_SIZE;
  int16_t slotIdx = sgMscFindRootSlot(root, rawName);
  if (slotIdx < 0) {
    sgMscUnlock();
    return false;
  }
  uint8_t* e = root + (size_t)slotIdx * 32;
  uint32_t fsize = sgRd32(e + 28);
  uint16_t firstCluster = sgRd16(e + 26);
  uint32_t chainClusters = sgMscCountChain(firstCluster);
  uint32_t maxReadable = chainClusters * SG_MSC_CLUSTER_BYTES;
  if (fsize > maxReadable) fsize = maxReadable;
  outMeta->name83 = sgMscFrom83Name(e);
  outMeta->size = fsize;
  outMeta->firstCluster = firstCluster;
  sgMscUnlock();
  return true;
}

static size_t sgMscReadClusterChunk(uint16_t cluster, size_t maxBytes, uint8_t* dst, uint16_t* outNextCluster) {
  if (outNextCluster) *outNextCluster = 0;
  if (!dst || maxBytes == 0 || !sgMscLock()) return 0;
  if (!sgMscDiskBuf || !sgMscFormatted || cluster < 2 || cluster >= SG_MSC_TOTAL_CLUSTERS + 2) {
    sgMscUnlock();
    return 0;
  }
  size_t n = maxBytes > SG_MSC_CLUSTER_BYTES ? SG_MSC_CLUSTER_BYTES : maxBytes;
  memcpy(dst, sgMscClusterPtr(cluster), n);
  uint16_t next = sgMscFatGet(cluster);
  if (outNextCluster) {
    *outNextCluster = (next >= 2 && next < SG_MSC_TOTAL_CLUSTERS + 2 && next < 0xFFF8) ? next : 0;
  }
  sgMscUnlock();
  return n;
}

static size_t sgMscUsedBytes() {
  if (!sgMscLock()) return 0;
  if (!sgMscDiskBuf || !sgMscFormatted) {
    sgMscUnlock();
    return 0;
  }
  uint32_t used = 0;
  for (uint16_t c = 2; c < SG_MSC_TOTAL_CLUSTERS + 2; c++) {
    if (sgMscFatGet(c) != 0) used++;
  }
  sgMscUnlock();
  return (size_t)used * SG_MSC_CLUSTER_BYTES;
}

static String sgMscBuildStatusJson(const char* msg = nullptr) {
  JsonDocument res;
  res["ok"] = true;
  res["type"] = "msc_status";
  if (msg && msg[0]) res["msg"] = msg;
  res["usbEnabled"] = sgMscUsbRegistered;
  res["totalKB"] = (SG_MSC_TOTAL_CLUSTERS * SG_MSC_CLUSTER_BYTES) / 1024UL;
  JsonArray files = res["files"].to<JsonArray>();
  bool allocated = false;
  bool mounted = false;
  bool writable = false;
  size_t usedBytes = 0;
  if (sgMscLock()) {
    allocated = (sgMscDiskBuf != nullptr && sgMscFormatted);
    mounted = sgMscMounted;
    writable = sgMscWritable;
    if (allocated) {
      uint32_t used = 0;
      for (uint16_t c = 2; c < SG_MSC_TOTAL_CLUSTERS + 2; c++) {
        if (sgMscFatGet(c) != 0) used++;
      }
      usedBytes = (size_t)used * SG_MSC_CLUSTER_BYTES;
      uint8_t* root = sgMscDiskBuf + SG_MSC_ROOT_START * SG_MSC_SECTOR_SIZE;
      for (uint16_t i = 0; i < SG_MSC_ROOT_ENTRIES; i++) {
        uint8_t* e = root + i * 32;
        if (e[0] == 0x00) break;
        if (e[0] == 0xE5 || (e[11] & 0x18) || e[11] == 0x0F) continue;
        JsonObject item = files.add<JsonObject>();
        item["name"] = sgMscFrom83Name(e);
        item["size"] = (unsigned long)sgRd32(e + 28);
      }
    }
    sgMscUnlock();
  }
  res["allocated"] = allocated;
  res["mounted"] = mounted;
  res["writable"] = writable;
  res["usedKB"] = usedBytes / 1024UL;
  String out;
  serializeJson(res, out);
  return out;
}

// TinyUSB MSC 回调
static int32_t sgMscOnRead(uint32_t lba, uint32_t offset, void* buffer, uint32_t bufsize) {
  if (!sgMscLock(pdMS_TO_TICKS(500))) return -1;
  if (!sgMscDiskBuf || !sgMscMounted) {
    sgMscUnlock();
    return -1;
  }
  uint64_t pos = (uint64_t)lba * SG_MSC_SECTOR_SIZE + offset;
  if (pos + bufsize > SG_MSC_TOTAL_BYTES) {
    sgMscUnlock();
    return -1;
  }
  memcpy(buffer, sgMscDiskBuf + pos, bufsize);
  sgMscUnlock();
  return (int32_t)bufsize;
}

static int32_t sgMscOnWrite(uint32_t lba, uint32_t offset, uint8_t* buffer, uint32_t bufsize) {
  if (!sgMscLock(pdMS_TO_TICKS(500))) return -1;
  if (!sgMscDiskBuf || !sgMscMounted || !sgMscWritable) {
    sgMscUnlock();
    return -1;
  }
  uint64_t pos = (uint64_t)lba * SG_MSC_SECTOR_SIZE + offset;
  if (pos + bufsize > SG_MSC_TOTAL_BYTES) {
    sgMscUnlock();
    return -1;
  }
  memcpy(sgMscDiskBuf + pos, buffer, bufsize);
  sgMscUnlock();
  return (int32_t)bufsize;
}

static bool sgMscOnStartStop(uint8_t power_condition, bool start, bool load_eject) {
  (void)power_condition;
  if (load_eject && !start) {
    if (sgMscLock(pdMS_TO_TICKS(100))) {
      sgMscMounted = false;
      sgMscUnlock();
    } else {
      sgMscMounted = false;
    }
    if (sgMscUsbRegistered) {
      sgUsbMsc.mediaPresent(false);
    }
  }
  return true;
}

static void sgMscInitUsb() {
  if (!sgMscMutex) {
    sgMscMutex = xSemaphoreCreateRecursiveMutex();
  }
  sgUsbMsc.vendorID("SG-DUCK");
  sgUsbMsc.productID("PSRAM FlashDisk");
  sgUsbMsc.productRevision("12.0");
  sgUsbMsc.onRead(sgMscOnRead);
  sgUsbMsc.onWrite(sgMscOnWrite);
  sgUsbMsc.onStartStop(sgMscOnStartStop);
  sgUsbMsc.isWritable(false);
  sgUsbMsc.mediaPresent(false); // 默认隐身不挂载，按需热插拔
  sgUsbMsc.begin(SG_MSC_TOTAL_SECTORS, SG_MSC_SECTOR_SIZE);
  sgMscUsbRegistered = true;
}

static bool sgMscMount(bool writable) {
  if (!sgMscUsbRegistered) return false;
  if (!sgMscFormatted && !sgMscFormatFat16()) return false;
  // 若已挂载先瞬时弹出再重挂，强制目标机刷新 FAT 缓存
  bool wasMounted = false;
  if (sgMscLock()) {
    wasMounted = sgMscMounted;
    if (wasMounted) sgMscMounted = false;
    sgMscUnlock();
  }
  if (wasMounted) {
    sgUsbMsc.mediaPresent(false);
    delay(800);
  }
  if (!sgMscLock()) return false;
  if (!sgMscDiskBuf || !sgMscFormatted) {
    sgMscUnlock();
    return false;
  }
  sgMscWritable = writable;
  sgMscMounted = true;
  sgMscUnlock();
  sgUsbMsc.isWritable(writable);
  sgUsbMsc.mediaPresent(true);
  return true;
}

static void sgMscEject() {
  if (sgMscLock()) {
    sgMscMounted = false;
    sgMscUnlock();
  } else {
    sgMscMounted = false;
  }
  if (sgMscUsbRegistered) {
    sgUsbMsc.mediaPresent(false);
  }
}

static void sgMscWipe() {
  sgMscEject();
  delay(60);
  uint8_t* oldBuf = nullptr;
  if (sgMscLock()) {
    sgMscStreamResetStateLocked();
    sgMscMounted = false;
    oldBuf = sgMscDiskBuf;
    sgMscDiskBuf = nullptr; // 先置空再释放，杜绝并发悬垂指针
    sgMscFormatted = false;
    sgMscWritable = false;
    sgMscUnlock();
  }
  if (oldBuf) {
    memset(oldBuf, 0, SG_MSC_TOTAL_BYTES);
    free(oldBuf);
  }
}
