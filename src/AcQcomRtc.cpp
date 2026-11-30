/*
 * Copyright (c) 2026, A64Core Contributors. All rights reserved.
 * Based on Linux drivers/rtc/rtc-pm8xxx.c and drivers/nvmem/qcom-spmi-sdam.c:
 *   Copyright (c) 2010-2011, Code Aurora Forum. All rights reserved.
 *   Copyright (c) 2017, 2020, The Linux Foundation. All rights reserved.
 *   Copyright (c) 2023, Linaro Limited.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>

// Shared SPMI transfer ABI with AcQcomSpmi
struct AcSpmiXfer {
  uint8_t  sid;
  uint8_t  reserved;
  uint16_t addr;
  uint8_t *buf;
  uint32_t len;
};

// PMK8350/PMK8280 RTC and SDAM register offsets (Linux rtc-pm8xxx.c & qcom-spmi-sdam.c)
static constexpr uint16_t kRtcCtrlOff    = 0x0046u;
static constexpr uint16_t kRtcReadOff    = 0x0048u;
static constexpr uint8_t  kRtcCtrlEnable = (1u << 7);

static constexpr uint16_t kSdamMemStart = 0x0040u;
static constexpr uint16_t kSdamSizeOff  = 0x0044u;

static bool
ReadPropU32 (IOService *provider, const char *name, uint32_t &outVal)
{
  OSObject *obj = provider->getProperty (name);
  if (obj == nullptr) {
    return false;
  }
  if (OSData *data = OSDynamicCast (OSData, obj)) {
    if (data->getLength () >= 4u) {
      outVal = *(const uint32_t *)data->getBytesNoCopy ();
      return true;
    }
  } else if (OSNumber *num = OSDynamicCast (OSNumber, obj)) {
    outVal = num->unsigned32BitValue ();
    return true;
  }
  return false;
}

static bool
ReadEntryU64 (IORegistryEntry *entry, const char *name, uint64_t &outVal)
{
  OSObject *obj = entry->getProperty (name);
  if (obj == nullptr) {
    return false;
  }
  if (OSData *data = OSDynamicCast (OSData, obj)) {
    if (data->getLength () >= 8u) {
      outVal = *(const uint64_t *)data->getBytesNoCopy ();
      return true;
    }
    if (data->getLength () >= 4u) {
      outVal = (uint64_t)(*(const uint32_t *)data->getBytesNoCopy ());
      return true;
    }
  } else if (OSNumber *num = OSDynamicCast (OSNumber, obj)) {
    outVal = num->unsigned64BitValue ();
    return true;
  }
  return false;
}

static bool
ReadEntryU32 (IORegistryEntry *entry, const char *name, uint32_t &outVal)
{
  OSObject *obj = entry->getProperty (name);
  if (obj == nullptr) {
    return false;
  }
  if (OSData *data = OSDynamicCast (OSData, obj)) {
    if (data->getLength () >= 4u) {
      outVal = *(const uint32_t *)data->getBytesNoCopy ();
      return true;
    }
  } else if (OSNumber *num = OSDynamicCast (OSNumber, obj)) {
    outVal = num->unsigned32BitValue ();
    return true;
  }
  return false;
}

static uint64_t
ReadCntvct ()
{
  uint64_t v = 0;
  __asm__ volatile ("isb; mrs %0, cntvct_el0" : "=r"(v));
  return v;
}

static uint64_t
ReadCntfrq ()
{
  uint64_t v = 0;
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(v));
  return v;
}

static uint32_t
ReadLe32 (const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
WriteLe32 (uint8_t *p, uint32_t v)
{
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

// Howard Hinnant civil-from-days algorithm for readable UTC log formatting
static void
FormatUnixUtc (uint64_t secs, uint32_t &yr, uint32_t &mo, uint32_t &dy, uint32_t &hr, uint32_t &mn, uint32_t &sc)
{
  uint64_t rem = secs % 86400ULL;
  int64_t  z   = (int64_t)(secs / 86400ULL) + 719468LL;
  int64_t  era = (z >= 0 ? z : (z - 146096LL)) / 146097LL;
  uint64_t doe = (uint64_t)(z - era * 146097LL);
  uint64_t yoe = (doe - doe / 1460ULL + doe / 36524ULL - doe / 146096ULL) / 365ULL;
  int64_t  y   = (int64_t)yoe + era * 400LL;
  uint64_t doy = doe - (365ULL * yoe + yoe / 4ULL - yoe / 100ULL);
  uint64_t mp  = (5ULL * doy + 2ULL) / 153ULL;
  uint64_t d   = doy - (153ULL * mp + 2ULL) / 5ULL + 1ULL;
  uint64_t m   = (mp < 10ULL) ? (mp + 3ULL) : (mp - 9ULL);
  if (m <= 2ULL) {
    y += 1LL;
  }

  yr = (uint32_t)y;
  mo = (uint32_t)m;
  dy = (uint32_t)d;
  hr = (uint32_t)(rem / 3600ULL);
  mn = (uint32_t)((rem % 3600ULL) / 60ULL);
  sc = (uint32_t)(rem % 60ULL);
}

class AcQcomRtc : public IOService {
OSDeclareDefaultStructors (AcQcomRtc)

  public : virtual bool start (IOService *provider) override;
  virtual void     stop (IOService *provider) override;
  virtual void     free () override;
  virtual IOReturn callPlatformFunction (const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                         void *param3, void *param4) override;

private:
  IOService      *mSpmi      = nullptr;
  IOLock         *mLock      = nullptr;
  const OSSymbol *mGetGmtSym = nullptr;
  const OSSymbol *mSetGmtSym = nullptr;

  uint8_t  mUsid         = 0;
  uint16_t mRtcBase      = 0x6100u;
  uint16_t mSdamBase     = 0x8500u;
  uint16_t mSdamOff      = 0x00BCu;
  uint32_t mSdamSize     = 0;
  uint32_t mOffset       = 0;
  bool     mSdamValid    = false;
  bool     mSdamWritable = false;

  IOReturn spmiRead (uint16_t addr, uint8_t *buf, uint32_t len);
  IOReturn spmiWrite (uint16_t addr, const uint8_t *buf, uint32_t len);
  IOReturn readRawSecs (uint32_t *outSecs);
  IOReturn getGmtTimeOfDay (uint64_t *outSecs, uint32_t *outNsecs);
  IOReturn setGmtTimeOfDay (uint64_t newSecs);
};

OSDefineMetaClassAndStructors (AcQcomRtc, IOService)

  IOReturn AcQcomRtc::spmiRead (uint16_t addr, uint8_t *buf, uint32_t len)
{
  if (mSpmi == nullptr) {
    return kIOReturnNotReady;
  }
  AcSpmiXfer req = {mUsid, 0u, addr, buf, len};
  return mSpmi->callPlatformFunction ("AcSpmiRead", false, &req, nullptr, nullptr, nullptr);
}

IOReturn
AcQcomRtc::spmiWrite (uint16_t addr, const uint8_t *buf, uint32_t len)
{
  if (mSpmi == nullptr) {
    return kIOReturnNotReady;
  }
  AcSpmiXfer req = {mUsid, 0u, addr, const_cast<uint8_t *> (buf), len};
  return mSpmi->callPlatformFunction ("AcSpmiWrite", false, &req, nullptr, nullptr, nullptr);
}

IOReturn
AcQcomRtc::readRawSecs (uint32_t *outSecs)
{
  if (outSecs == nullptr) {
    return kIOReturnBadArgument;
  }

  uint16_t readAddr = (uint16_t)(mRtcBase + kRtcReadOff);
  uint8_t  val[4]   = {};
  IOReturn kr       = spmiRead (readAddr, val, sizeof (val));
  if (kr != kIOReturnSuccess) {
    return kr;
  }

  // Re-read LSB to detect carry-over during the 4-byte read (Linux pm8xxx_rtc_read_raw)
  uint8_t lsb2 = 0;
  kr           = spmiRead (readAddr, &lsb2, 1u);
  if (kr != kIOReturnSuccess) {
    return kr;
  }
  if (lsb2 < val[0]) {
    kr = spmiRead (readAddr, val, sizeof (val));
    if (kr != kIOReturnSuccess) {
      return kr;
    }
  }

  *outSecs = ReadLe32 (val);
  return kIOReturnSuccess;
}

IOReturn
AcQcomRtc::getGmtTimeOfDay (uint64_t *outSecs, uint32_t *outNsecs)
{
  if (outSecs == nullptr) {
    return kIOReturnBadArgument;
  }

  IOLockLock (mLock);
  uint32_t rawSecs = 0;
  IOReturn kr      = readRawSecs (&rawSecs);
  uint32_t off     = mOffset;
  IOLockUnlock (mLock);

  if (kr != kIOReturnSuccess) {
    return kr;
  }

  // Match Linux rtc-pm8xxx.c 32-bit modular addition: secs = raw_secs + offset
  uint32_t utc32 = (uint32_t)(rawSecs + off);
  *outSecs       = (uint64_t)utc32;
  if (outNsecs != nullptr) {
    *outNsecs = 0u;
  }
  return kIOReturnSuccess;
}

IOReturn
AcQcomRtc::setGmtTimeOfDay (uint64_t newSecs)
{
  IOLockLock (mLock);
  uint32_t rawSecs = 0;
  IOReturn kr      = readRawSecs (&rawSecs);
  if (kr != kIOReturnSuccess) {
    IOLockUnlock (mLock);
    return kr;
  }

  uint32_t oldOff = mOffset;
  uint32_t newOff = (uint32_t)((uint32_t)newSecs - rawSecs);
  mOffset         = newOff;

  IOReturn wrKr = kIOReturnSuccess;
  if (mSdamWritable && (newOff != oldOff)) {
    uint8_t buf[4];
    WriteLe32 (buf, newOff);
    wrKr = spmiWrite ((uint16_t)(mSdamBase + mSdamOff), buf, sizeof (buf));
  }
  IOLockUnlock (mLock);

  uint32_t yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
  FormatUnixUtc (newSecs, yr, mo, dy, hr, mn, sc);
  IOLog (
    "AcQcomRtc: setGMTTimeOfDay -> %04u-%02u-%02u %02u:%02u:%02u UTC (raw=%u off=0x%08x->0x%08x sdamWr=%u kr=0x%x)\n",
    yr, mo, dy, hr, mn, sc, rawSecs, oldOff, newOff, mSdamWritable ? 1u : 0u, wrKr);
  return kIOReturnSuccess;
}

bool
AcQcomRtc::start (IOService *provider)
{
  if (!IOService::start (provider)) {
    return false;
  }

  mLock      = IOLockAlloc ();
  mGetGmtSym = OSSymbol::withCString ("getGMTTimeOfDay");
  mSetGmtSym = OSSymbol::withCString ("setGMTTimeOfDay");
  if ((mLock == nullptr) || (mGetGmtSym == nullptr) || (mSetGmtSym == nullptr)) {
    return false;
  }

  uint32_t v = 0;
  if (ReadPropU32 (provider, "rtc-usid", v) && (v <= 15u)) {
    mUsid = (uint8_t)v;
  }
  if (ReadPropU32 (provider, "rtc-base", v) && (v <= 0xFF00u)) {
    mRtcBase = (uint16_t)v;
  }
  if (ReadPropU32 (provider, "sdam-base", v) && (v <= 0xFF00u)) {
    mSdamBase = (uint16_t)v;
  }
  if (ReadPropU32 (provider, "sdam-offset", v) && (v <= 0xFCu)) {
    mSdamOff = (uint16_t)v;
  }

  OSDictionary *match = IOService::serviceMatching ("AcQcomSpmi");
  if (match != nullptr) {
    mSpmi = IOService::waitForMatchingService (match, 5000000000ULL);
    match->release ();
  }
  if (mSpmi == nullptr) {
    IOLog ("AcQcomRtc: timed out waiting for AcQcomSpmi\n");
    return false;
  }

  uint32_t rtcPpid  = ((uint32_t)mUsid << 8) | ((uint32_t)mRtcBase >> 8);
  uint32_t sdamPpid = ((uint32_t)mUsid << 8) | ((uint32_t)mSdamBase >> 8);
  uint32_t rtcApid  = 0xFFFFu;
  uint32_t rtcEe    = 0xFFu;
  uint32_t sdamApid = 0xFFFFu;
  uint32_t sdamEe   = 0xFFu;
  (void)mSpmi->callPlatformFunction ("AcSpmiGetApidInfo", false, (void *)(uintptr_t)rtcPpid, &rtcApid, &rtcEe, nullptr);
  (void)mSpmi->callPlatformFunction ("AcSpmiGetApidInfo", false, (void *)(uintptr_t)sdamPpid, &sdamApid, &sdamEe,
                                     nullptr);

  uint8_t  ctrl = 0;
  IOReturn kr   = spmiRead ((uint16_t)(mRtcBase + kRtcCtrlOff), &ctrl, 1u);
  if (kr != kIOReturnSuccess) {
    IOLog ("AcQcomRtc: failed to read RTC_CTRL 0x%04x kr=0x%x (apid=%u)\n", (uint32_t)(mRtcBase + kRtcCtrlOff), kr,
           rtcApid);
    return false;
  }

  // Only enable RTC if disabled and APPS EE owns write access to the RTC peripheral
  if (((ctrl & kRtcCtrlEnable) == 0u) && (rtcEe == 0u)) {
    uint8_t enCtrl = ctrl | kRtcCtrlEnable;
    (void)spmiWrite ((uint16_t)(mRtcBase + kRtcCtrlOff), &enCtrl, 1u);
    (void)spmiRead ((uint16_t)(mRtcBase + kRtcCtrlOff), &ctrl, 1u);
  }

  uint32_t rawSecs = 0;
  kr               = readRawSecs (&rawSecs);
  if (kr != kIOReturnSuccess) {
    IOLog ("AcQcomRtc: failed to read RTC_READ 0x%04x kr=0x%x\n", (uint32_t)(mRtcBase + kRtcReadOff), kr);
    return false;
  }

  // Read SDAM size and persisted 32-bit RTC offset (e.g. PMIC SDAM6 @ 0x8500 + 0xbc)
  uint32_t sdamOffVal = 0;
  uint8_t  sdamSzReg  = 0;
  if (spmiRead ((uint16_t)(mSdamBase + kSdamSizeOff), &sdamSzReg, 1u) == kIOReturnSuccess) {
    mSdamSize = (uint32_t)sdamSzReg * 32u;
    if ((mSdamOff >= kSdamMemStart) && ((uint32_t)mSdamOff + 4u <= (uint32_t)kSdamMemStart + mSdamSize)) {
      uint8_t offBuf[4] = {};
      if (spmiRead ((uint16_t)(mSdamBase + mSdamOff), offBuf, sizeof (offBuf)) == kIOReturnSuccess) {
        sdamOffVal    = ReadLe32 (offBuf);
        mSdamValid    = true;
        mSdamWritable = (sdamEe == 0u);
      }
    }
  }

  // Read optional generic UEFI boot-time snapshot from /chosen for systems where UEFI
  // stores the RTC offset in NVRAM (e.g. RTCInfo) rather than PMIC SDAM.
  bool     hasUefiProp = false;
  bool     hasUefiTime = false;
  uint64_t uefiUtc     = 0;
  uint64_t uefiCnt     = 0;
  uint64_t uefiRawDt   = 0;
  uint64_t uefiElapsed = 0;
  int32_t  uefiTz      = 0x07FF;
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath ("/chosen", gIODTPlane)) {
    uint32_t tzRaw = 0x07FFu;
    if (ReadEntryU64 (chosen, "boot-time-utc", uefiUtc)) {
      hasUefiProp = true;
      if (ReadEntryU32 (chosen, "boot-time-zone", tzRaw)) {
        uefiTz = (int32_t)tzRaw;
      }
      if (uefiUtc >= 1577836800ULL) {
        hasUefiTime = true;
        if (ReadEntryU64 (chosen, "boot-time-cntvct", uefiCnt)) {
          uint64_t nowCnt = ReadCntvct ();
          uint64_t frq    = ReadCntfrq ();
          if ((nowCnt >= uefiCnt) && (frq != 0ULL)) {
            uefiRawDt = (nowCnt - uefiCnt) / frq;
            // Guard against CNTVOFF_EL2 discontinuities between UEFI hypervisor and EL2 monitor
            if (uefiRawDt <= 300ULL) {
              uefiElapsed = uefiRawDt;
            }
          }
        }
      }
    }
    chosen->release ();
  }

  // Optional static local-to-UTC adjustment (seconds) if firmware reports local time with tz=2047
  uint32_t tzAdjU32 = 0;
  int32_t  tzAdjSec = 0;
  if (ReadPropU32 (provider, "rtc-uefi-tz-offset-sec", tzAdjU32)) {
    tzAdjSec = (int32_t)tzAdjU32;
  }

  static constexpr uint32_t kMinValidUtc = 1577836800u; // 2020-01-01 00:00:00 UTC
  const char               *src          = "raw";
  uint32_t                  sdamUtc32    = (uint32_t)(rawSecs + sdamOffVal);
  if (mSdamValid && (sdamOffVal != 0u) && (sdamUtc32 >= kMinValidUtc)) {
    mOffset = sdamOffVal;
    src     = "sdam";
  } else if (hasUefiTime) {
    int64_t adjUtc = (int64_t)(uefiUtc + uefiElapsed) + (int64_t)tzAdjSec;
    if (adjUtc > 0LL) {
      mOffset = (uint32_t)((uint32_t)(uint64_t)adjUtc - rawSecs);
      src     = "uefi-seed";
    } else {
      mOffset = sdamOffVal;
    }
  } else {
    mOffset = sdamOffVal;
  }

  uint32_t utc32 = (uint32_t)(rawSecs + mOffset);
  uint32_t yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
  FormatUnixUtc ((uint64_t)utc32, yr, mo, dy, hr, mn, sc);

  uint32_t uy = 0, um = 0, ud = 0, uh = 0, un = 0, us = 0;
  if (hasUefiProp) {
    FormatUnixUtc (uefiUtc, uy, um, ud, uh, un, us);
  }

  IOLog ("AcQcomRtc: src=%s rtc(raw=%u) sdam(off=0x%08x wr=%u) uefi(%04u-%02u-%02u %02u:%02u:%02u dt=%llus rawDt=%llus "
         "tz=%d) -> %04u-%02u-%02u %02u:%02u:%02u UTC\n",
         src, rawSecs, sdamOffVal, mSdamWritable ? 1u : 0u, uy, um, ud, uh, un, us, (unsigned long long)uefiElapsed,
         (unsigned long long)uefiRawDt, uefiTz, yr, mo, dy, hr, mn, sc);

  registerService ();
  publishResource ("IORTC", this);
  return true;
}

IOReturn
AcQcomRtc::callPlatformFunction (const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                 void *param3, void *param4)
{
  if (functionName != nullptr) {
    if (functionName == mGetGmtSym) {
      return getGmtTimeOfDay ((uint64_t *)param1, (uint32_t *)param2);
    }
    if (functionName == mSetGmtSym) {
      if (param1 == nullptr) {
        return kIOReturnBadArgument;
      }
      return setGmtTimeOfDay (*(const uint64_t *)param1);
    }
  }

  return IOService::callPlatformFunction (functionName, waitForFunction, param1, param2, param3, param4);
}

void
AcQcomRtc::stop (IOService *provider)
{
  IOService::stop (provider);
}

void
AcQcomRtc::free ()
{
  if (mSpmi != nullptr) {
    mSpmi->release ();
    mSpmi = nullptr;
  }
  if (mGetGmtSym != nullptr) {
    mGetGmtSym->release ();
    mGetGmtSym = nullptr;
  }
  if (mSetGmtSym != nullptr) {
    mSetGmtSym->release ();
    mSetGmtSym = nullptr;
  }
  if (mLock != nullptr) {
    IOLockFree (mLock);
    mLock = nullptr;
  }
  IOService::free ();
}
