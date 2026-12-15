// SPDX-License-Identifier: BSD-3-Clause OR GPL-2.0-only
#include "rtw8851be_power.h"
#include "rtw8851be_station_ccmp.h"
#include "rtw8851be_schedule.h"

#include "dma.h"
#include "coex_plan.h"
#include "pipe_server.h"
#include "proxy.h"
#include "rtw89_elm.h"
#include "rtw89_fw.h"
#include "rtw89_loopback_frame.h"
#include "rtw89_mac_phy.h"
#include "rtw89_probe_frame.h"
#include "rtw89_radiotap.h"
#include "rtw89_regs.h"
#include "rtw89_rx.h"
#include "rtw89_txrx.h"
#include "wifi_sta.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <functional>
#include <initializer_list>
#include <memory>
#include <sstream>
#include <thread>

namespace rtw89 {
namespace {

// AX registers and power transitions from Linux rtw89/rtw8851b.c, reg.h,
// efuse.c and mac.c. These differ from rtw8922a's BE register window.
constexpr std::uint32_t bit(unsigned n) { return 1u << n; }
constexpr std::uint32_t kSysIso = 0x0000;
constexpr std::uint32_t kSysFunc = 0x0002;
constexpr std::uint32_t kSysPower = 0x0004;
constexpr std::uint32_t kSysClock = 0x0008;
constexpr std::uint32_t kEfuseControl = 0x0030;
constexpr std::uint32_t kSysSdio = 0x0070;
constexpr std::uint32_t kPlatform = 0x0088;
constexpr std::uint32_t kLowPower = 0x0090;
constexpr std::uint32_t kPmcDebug = 0x00cc;
constexpr std::uint32_t kSysConfig = 0x00f0;
constexpr std::uint32_t kWcpuControl = 0x01e0;
constexpr std::uint32_t kLdoOn = 0x0204;
constexpr std::uint32_t kAnalogOn = 0x0224;
constexpr std::uint32_t kXtalSerial = 0x0270;
constexpr std::uint32_t kXtalConfig = 0x0274;
constexpr std::uint32_t kEeskPinmux = 0x02d8;
constexpr std::uint32_t kGpioPullLow = 0x02e4;
constexpr std::uint32_t kRfControl = 0x02f0;
constexpr std::uint32_t kRfAfeDigital = bit(17);
constexpr std::uint8_t kXtalRfPath0 = 0x80;
constexpr std::uint8_t kXtalRfPath1 = 0x81;
constexpr std::uint8_t kXtalRfPowerMask = 0x07;
constexpr std::uint32_t kPcieInit = 0x1000;
constexpr std::uint32_t kPcieStop = 0x1010;
constexpr std::uint32_t kPcieBusy = 0x101c;
constexpr std::uint32_t kDmac = 0x8400;
constexpr std::uint32_t kDmacClock = 0x8404;
constexpr std::uint32_t kCmac = 0xc000;
constexpr std::uint32_t kCmacClock = 0xc004;
constexpr std::uint32_t kCmacRx = bit(28);
constexpr std::uint32_t kCmacTxRx = bit(29) | kCmacRx;
constexpr std::uint32_t kForceCmacRegisterClock = bit(15);
constexpr std::uint8_t kBasebandResetRelease = 3;
constexpr std::uint32_t kAxBasebandWindow = 0x10000;
constexpr std::uint32_t kMacHciFunc = 0x8380;
constexpr std::uint32_t kSystemPowerReady = bit(17);
constexpr std::uint32_t kMacPowerOn = bit(8);
constexpr std::uint32_t kMacPowerOff = bit(9);
constexpr std::uint32_t kWlanOn = bit(16);
constexpr std::uint32_t kIsolation = bit(8);
constexpr std::uint32_t kEfusePowerHigh = bit(15);
constexpr std::uint32_t kEfusePowerLow = bit(14);
constexpr std::uint32_t kPmcWriteUnmask = bit(2);
constexpr std::uint32_t kXtalBusy = bit(31);
constexpr std::uint32_t kEfuseReady = bit(29);
constexpr std::uint16_t kEfuseCutOffset = 0x5ea;
constexpr std::uint32_t kMacDle = bit(26) | bit(23);
constexpr std::uint32_t kDlePageConfigMask = 0x1fff3f03u;
constexpr std::uint32_t kWcpuEnable = bit(1);
constexpr std::uint32_t kWcpuDownload = bit(0);
constexpr std::uint32_t kWcpuH2cReady = bit(1);
constexpr std::uint32_t kWcpuDownloadReady = bit(2);
constexpr std::uint32_t kWcpuStatus = 0xe0;
constexpr std::uint32_t kStopAllDma = bit(20) | bit(19) | 0x00070f03u;
constexpr std::uint32_t kStopChannel12 = bit(18);
constexpr std::uint32_t kStopPcieIo = bit(20);
constexpr std::uint32_t kStopWritePointerDma = bit(19);
constexpr std::uint32_t kPcieBusyMask = kStopAllDma | bit(22) | bit(21);
constexpr std::uint32_t kStopRxq = bit(0);
constexpr std::uint32_t kStopRpq = bit(1);
constexpr std::uint32_t kTxHciEnable = bit(11);
constexpr std::uint32_t kRxHciEnable = bit(13);
constexpr std::uint32_t kRxqIndex = 0x1050;
constexpr std::uint32_t kRpqIndex = 0x1054;
constexpr std::uint32_t kChannel12Index = 0x1080;
constexpr std::uint32_t kChannel12Count = 0x1038;
constexpr std::uint32_t kChannel12BaseLow = 0x1160;
constexpr std::uint32_t kChannel12Ram = 0x1228;
constexpr std::uint32_t kHciOption = 0x0074;
constexpr std::uint32_t kWakePcie = bit(5);
constexpr std::uint16_t kRingEntries = 16;
constexpr std::uint16_t kInactiveRingEntries = 2;
constexpr std::uint16_t kRxBufferSize = DmaPool::kPageBytes;
using AxRxBuffers = std::array<DmaBuf, kRtl8851beRxEntries>;

struct XtalWrite { std::uint8_t addr, mask, value; };

bool expected_board(const RegProxy &proxy) {
  return proxy.is_open() && proxy.vendor() == 0x10ec && proxy.device() == 0xb851 &&
         proxy.subsystem_id() == 0xe100105b && proxy.bar_len() >= 0x10000;
}

bool failure(std::string &error, const char *stage) {
  error = std::string("RTL8851BE ") + stage;
  return false;
}

bool poll(RegProxy &proxy, std::uint32_t addr, std::uint32_t mask, std::uint32_t want,
          std::chrono::steady_clock::time_point deadline, std::uint32_t &last,
          std::chrono::milliseconds interval = std::chrono::milliseconds(1)) {
  do {
    last = proxy.read32(addr);
    if (proxy.failed() || last == 0xffffffffu || last == 0xeaeaeaeau) return false;
    if ((last & mask) == want) return true;
    if (interval.count()) std::this_thread::sleep_for(interval);
    else std::this_thread::yield();
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

bool poll(RegProxy &proxy, std::uint32_t addr, std::uint32_t mask, std::uint32_t want,
          std::chrono::milliseconds timeout, std::uint32_t &last) {
  return poll(proxy, addr, mask, want, std::chrono::steady_clock::now() + timeout, last);
}

bool program_xtal(RegProxy &proxy, std::initializer_list<XtalWrite> operations) {
  for (const auto &[addr, mask, value] : operations) {
    const auto command = kXtalBusy | (std::uint32_t{mask} << 16) | (std::uint32_t{value} << 8) | addr;
    std::uint32_t status = 0;
    if (!proxy.write32(kXtalSerial, command) ||
        !poll(proxy, kXtalSerial, kXtalBusy, 0, std::chrono::milliseconds(50), status)) return false;
  }
  return true;
}

bool read_efuse(RegProxy &proxy, std::uint16_t address, std::span<std::uint8_t> out) {
  using namespace std::chrono_literals;
  bool ok = proxy.set8(kPmcDebug, kPmcWriteUnmask) && proxy.set16(kSysIso, kEfusePowerLow);
  std::this_thread::sleep_for(1ms);
  ok = ok && proxy.set16(kSysIso, kEfusePowerHigh) && proxy.clear16(kSysIso, kIsolation);
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  for (auto &value : out) {
    std::uint32_t ctl = 0;
    const auto now = std::chrono::steady_clock::now();
    // Most reads acknowledge in far less than a millisecond. A Windows timer
    // sleep for each byte can exceed the entire recovery watchdog window.
    if (!ok || now >= deadline || !proxy.write32(kEfuseControl, std::uint32_t{address++} << 16) ||
        !poll(proxy, kEfuseControl, kEfuseReady, kEfuseReady, (std::min)(deadline, now + 50ms), ctl, 0ms)) {
      ok = false;
      break;
    }
    value = static_cast<std::uint8_t>(ctl);
  }
  // Always turn isolation and write protection back on, even on timeout.
  bool isolated = proxy.set16(kSysIso, kIsolation);
  isolated = proxy.clear16(kSysIso, kEfusePowerHigh) && isolated;
  std::this_thread::sleep_for(1ms);
  isolated = proxy.clear16(kSysIso, kEfusePowerLow) && isolated;
  isolated = proxy.clear8(kPmcDebug, kPmcWriteUnmask) && isolated;
  return ok && isolated;
}

bool update(RegProxy &proxy, std::uint32_t reg, std::uint32_t mask, std::uint32_t value) {
  const auto old = proxy.read32(reg);
  return !proxy.failed() && old != 0xffffffffu && proxy.write32(reg, (old & ~mask) | value);
}

bool stop_pcie_dma(RegProxy &proxy) {
  std::uint32_t status = 0;
  return proxy.set32(kPcieStop, kStopAllDma) &&
         proxy.clear32(kPcieInit, kTxHciEnable | kRxHciEnable) &&
         poll(proxy, kPcieBusy, kPcieBusyMask, 0, std::chrono::milliseconds(50), status);
}

bool reset_wcpu(RegProxy &proxy) {
  constexpr std::uint32_t kApbWrapper = bit(2);
  constexpr std::uint32_t kPlatformEnable = bit(0);
  return proxy.clear32(kPlatform, kWcpuEnable) &&
         proxy.clear32(kWcpuControl, kWcpuDownload | kWcpuH2cReady | kWcpuDownloadReady) &&
         proxy.clear32(kSysClock, bit(14)) && proxy.clear32(kPlatform, kApbWrapper) &&
         proxy.set32(kPlatform, kApbWrapper) && proxy.clear32(kPlatform, kPlatformEnable) &&
         proxy.set32(kPlatform, kPlatformEnable);
}

bool initialize_firmware_queues(RegProxy &proxy, std::string &error) {
  using namespace std::chrono_literals;
  // rtw8851b_dle_mem_pcie[RTW89_QTA_DLFW]: 1,024 unlinked 64-byte WDE
  // pages, then 64 linked and 960 unlinked 128-byte PLE pages.
  constexpr std::uint32_t kPleStart = (1024u * 64u) / (8u * 1024u);
  constexpr std::uint32_t kPleConfig = 1u | (kPleStart << 8) | (64u << 16);
  constexpr std::uint32_t kPreInitDmac = bit(30) | bit(29) | bit(22) | bit(18);
  std::uint32_t status = 0;
  if (!stop_pcie_dma(proxy)) {
    return failure(error, "could not verify idle PCIe DMA before ROM setup");
  }
  if (!proxy.write32(kDmac, kPreInitDmac) || !proxy.write32(kDmacClock, bit(18) | bit(9)) ||
      !proxy.set32(kDmacClock, kMacDle) || !update(proxy, 0x8c08, kDlePageConfigMask, 0) ||
      !update(proxy, 0x9008, kDlePageConfigMask, kPleConfig)) return failure(error, "AX DLE page setup failed");
  // Normal SCC reserves 48 WCPU pages. Firmware download uses the same
  // minimum and zero maximum overrides from Linux wde_qt4.
  if (!proxy.write32(0x8c40, 0) || !proxy.write32(0x8c44, 48) ||
      !proxy.write32(0x8c4c, 0) || !proxy.write32(0x8c50, 0)) return failure(error, "WDE quotas failed");
  constexpr std::array<std::uint32_t, 11> kPleQuotas{0, 0, 16, 48, 0, 0, 0, 0, 0, 0, 0};
  for (std::uint32_t i = 0; i < kPleQuotas.size(); ++i) {
    const auto quota = kPleQuotas[i];
    if (!proxy.write32(0x9040 + i * 4, quota | (quota << 16))) return failure(error, "PLE quotas failed");
  }
  if (!proxy.set32(kDmac, kMacDle) || !poll(proxy, 0x8d00, 3, 3, 20ms, status) ||
      !poll(proxy, 0x9100, 3, 3, 20ms, status)) return failure(error, "WDE or PLE did not become ready");
  if (!update(proxy, 0x8a00, 0xc09, 0) || !proxy.write32(0x8a04, 40u << 16) ||
      !proxy.set32(0x8a00, bit(3))) return failure(error, "H2C flow control setup failed");
  return true;
}

bool initialize_runtime_dmac(RegProxy &proxy, std::string &error) {
  using namespace std::chrono_literals;
  if (!stop_pcie_dma(proxy)) return failure(error, "could not quiesce DMA before changing WDE/PLE layout");

  // Linux rtw8851b_dle_mem_pcie[RTW89_QTA_SCC], dmac_func_en_ax and dle_mix_cfg_ax.
  constexpr std::uint32_t kDmacFunctions = 0xfb7d0000 | bit(17) | bit(15);
  constexpr std::uint32_t kDmacClocks = 0x0b1f0200 | kMacDle;
  constexpr std::uint32_t kWdePages = 512;
  constexpr std::uint32_t kPleStart = (kWdePages * 64u) / (8u * 1024u);
  constexpr std::uint32_t kPleConfig = 1u | (kPleStart << 8) | (496u << 16);
  constexpr std::uint32_t kHfcControl = 0x8a00;
  constexpr std::uint32_t kHfcFields = 0xfffu;
  std::uint32_t status = 0;
  const auto quota = [](std::uint32_t min, std::uint32_t max) { return min | (max << 16); };
  if (!proxy.clear32(kHfcControl, bit(3) | bit(0)) ||
      !proxy.write32(kDmac, kDmacFunctions) || !proxy.write32(kDmacClock, kDmacClocks) ||
      !update(proxy, 0x8c08, kDlePageConfigMask, kWdePages << 16) ||
      !update(proxy, 0x9008, kDlePageConfigMask, kPleConfig) ||
      !proxy.write32(0x8c40, quota(448, 448)) || !proxy.write32(0x8c44, quota(48, 48)) ||
      !proxy.write32(0x8c4c, 0) || !proxy.write32(0x8c50, quota(16, 16))) {
    return failure(error, "could not configure SCC data buffer layout and WDE quotas");
  }
  constexpr std::array<std::uint16_t, 11> kPleMin{147, 0, 16, 20, 17, 13, 89, 0, 32, 14, 8};
  constexpr std::array<std::uint16_t, 11> kPleMax{147, 0, 16, 20, 157, 13, 229, 0, 172, 14, 24};
  for (std::uint32_t i = 0; i < kPleMin.size(); ++i) {
    if (!proxy.write32(0x9040 + i * 4, quota(kPleMin[i], kPleMax[i]))) {
      return failure(error, "could not program SCC PLE quotas");
    }
  }
  if (!proxy.set32(kDmac, kMacDle) || !poll(proxy, 0x8d00, 3, 3, 20ms, status) ||
      !poll(proxy, 0x9100, 3, 3, 20ms, status)) return failure(error, "SCC WDE or PLE did not become ready");

  // rtw8851b_hfc_chcfg_pcie: four data queues, management and high-priority.
  // Only firmware command DMA is re-enabled after these queues are configured.
  for (const std::uint32_t channel : {0u, 1u, 2u, 3u, 8u, 9u}) {
    const auto limit = channel < 4 ? quota(5, 343) : quota(4, 344);
    if (!proxy.write32(0x8a10 + 4 * channel, limit)) return failure(error, "SCC channel flow control setup failed");
  }
  constexpr std::uint32_t kPublicPages = 448;
  if (!proxy.write32(0x8a04, (40u << 16) | 2u) ||
      !proxy.write32(0x8a90, kPublicPages) || !proxy.write32(0x8a94, kPublicPages) ||
      !proxy.write32(0x8aa0, 0) || !proxy.write32(0x8aa4, 0) ||
      !update(proxy, kHfcControl, kHfcFields, bit(4) | bit(3) | bit(0))) {
    return failure(error, "SCC public page flow control setup failed");
  }
  // The six channel minimums already reserve 28 pages. Check the total of
  // used and available pages, as in Linux hfc_pub_info_chk().
  std::this_thread::sleep_for(1ms);
  const auto available = proxy.read32(0x8a9c) & 0x1fff;
  const auto used = proxy.read32(0x8a98);
  const auto used_pages = (used & 0x1fff) + ((used >> 16) & 0x1fff);
  if (proxy.failed() || available + used_pages != kPublicPages) {
    error = "RTL8851BE SCC host page accounting mismatch (available " + std::to_string(available) +
            ", used " + std::to_string(used_pages) + ")";
    return false;
  }
  constexpr std::uint32_t kScheduler = 0x9e10;
  if (!proxy.set8(kScheduler, 1) || !poll(proxy, kScheduler, bit(31), bit(31), 20ms, status) ||
      !update(proxy, kScheduler, bit(29) | bit(28), bit(29)) ||
      !proxy.write32(0x9c04, 0x02a95a95) || !proxy.write32(0x9c14, 0xaa55) ||
      !proxy.set32(0x9c00, bit(1) | bit(0)) || !proxy.write32(0x9c40, 0x010e05f0) ||
      !update(proxy, 0x9d00, bit(11), (7u << 8) | (7u << 1)) || !proxy.set32(0x9d04, 3)) {
    return failure(error, "SCC station scheduler or MPDU control did not initialize");
  }
  return true;
}

bool check_cmac_and_baseband(RegProxy &proxy, std::string &error) {
  using namespace std::chrono_literals;
  // Enable clocks and register access without enabling the CMAC TX/RX gates.
  // The RF front end remains off until board tables and calibration are in place.
  constexpr std::uint32_t kCmacClocks = bit(30) | 0x3f;
  constexpr std::uint32_t kCmacFunctions = bit(31) | bit(30) | 0x3f;
  constexpr std::uint32_t kAddressCam = 0xce34;
  constexpr std::uint32_t kAddressCamClear = bit(8);
  std::uint32_t status = 0;
  if (!proxy.set32(kCmacClock, kCmacClocks) ||
      !update(proxy, kCmac, kCmacTxRx, kCmacFunctions) ||
      !update(proxy, 0xc33c, 0x7f, 0x47) || !proxy.set32(0xc3fc, bit(1)) ||
      !update(proxy, 0xc340, bit(5), 0x1f) || !update(proxy, 0xc338, 0x1f, 0x18) ||
      !update(proxy, kAddressCam, 0xff0000, 0x7f0000 | kAddressCamClear | bit(0)) ||
      !poll(proxy, kAddressCam, kAddressCamClear, 0, 20ms, status)) {
    return failure(error, "CMAC address CAM did not initialize with TX/RX disabled");
  }

  // Release the digital baseband resets and confirm that the RTL8851B
  // baseband register window is reachable. No radio tables are applied here.
  if (!proxy.set8(kSysFunc, kBasebandResetRelease) || !proxy.write8(0x8040, 0x0e)) {
    return failure(error, "could not release the digital baseband resets");
  }
  constexpr std::array<std::uint32_t, 3> kProbeRegisters{0x0704, 0x4004, 0x4008};
  bool readable = false;
  std::array<std::uint32_t, kProbeRegisters.size()> values{};
  std::size_t index = 0;
  for (const auto address : kProbeRegisters) {
    const auto value = proxy.read32(kAxBasebandWindow + address);
    values[index++] = value;
    readable |= value != 0 && !rtw89_regs::invalid_phy_read(value);
  }
  if (proxy.failed() || !readable) {
    std::ostringstream detail;
    detail << "RTL8851BE digital baseband register window did not respond:" << std::hex;
    for (std::size_t i = 0; i < values.size(); ++i)
      detail << " [0x" << kAxBasebandWindow + kProbeRegisters[i] << "]=0x" << values[i];
    error = detail.str();
    return false;
  }
  return true;
}

std::span<const std::uint8_t> phy_table(const FirmwareImage &image, std::uint32_t id) {
  // fw.h: reg2 payload, AID 0 for RTL8851B.
  const auto element = std::ranges::find_if(image.elements, [id](const FirmwareElement &item) {
    return item.id == id && item.aid == 0;
  });
  return element == image.elements.end() ? std::span<const std::uint8_t>{}
                                         : image.bytes_at(element->payload_offset, element->size);
}

bool load_ax_phy_table(RegProxy &proxy, std::span<const std::uint8_t> payload,
                       std::uint32_t readback_register, std::string &error) {
  constexpr std::size_t kEntrySize = 8;
  if (payload.empty() || payload.size() % kEntrySize != 0)
    return failure(error, "firmware PHY table has an invalid length");
  const auto valid_register = [&](std::uint32_t offset) {
    return offset < kAxBasebandWindow && (offset & 3) == 0 &&
           kAxBasebandWindow + offset + sizeof(std::uint32_t) <= proxy.bar_len();
  };
  const auto delay_entry = [](std::uint32_t offset) { return offset >= 0xf9 && offset <= 0xfe; };
  for (std::size_t i = 0; i < payload.size(); i += kEntrySize) {
    const auto offset = read_le32(payload.data() + i);
    if (!valid_register(offset) && !delay_entry(offset))
      return failure(error, "firmware PHY table has an invalid register address");
  }
  // CMAC TX/RX and frame DMA are kept stopped by the caller.
  constexpr std::array kDelaysUs{1, 5, 50, 1000, 5000, 50000};
  constexpr std::uint32_t kBypassRegister = 0xbabecafe;
  std::optional<std::uint32_t> readback_expected;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  for (std::size_t i = 0; i < payload.size(); i += kEntrySize) {
    if (std::chrono::steady_clock::now() >= deadline)
      return failure(error, "firmware PHY table setup timed out");
    const auto offset = read_le32(payload.data() + i);
    const auto value = read_le32(payload.data() + i + 4);
    if (delay_entry(offset)) {
      std::this_thread::sleep_for(std::chrono::microseconds(kDelaysUs[offset - 0xf9]));
    } else if (value != kBypassRegister) {
      if (!proxy.write32(kAxBasebandWindow + offset, value))
        return failure(error, "firmware PHY table register write failed");
      if (offset == readback_register) readback_expected = value;
    }
  }
  if (!readback_expected)
    return failure(error, "firmware PHY table does not include the readback register");
  const auto actual = proxy.read32(kAxBasebandWindow + readback_register);
  if (!proxy.failed() && actual == *readback_expected) return true;
  std::ostringstream detail;
  detail << "RTL8851BE PHY table readback at 0x" << std::hex << readback_register
         << " was 0x" << actual << ", expected 0x" << *readback_expected;
  error = detail.str();
  return false;
}

bool initialize_nctl(RegProxy &proxy, std::span<const std::uint8_t> table, std::string &error) {
  using namespace std::chrono_literals;
  // rtw89_phy_preinit_rf_nctl_ax: set the IQK/DPK clocks, take only RF
  // path A out of reset, and test the NCTL interface before loading it.
  constexpr auto kNctlConfig = kAxBasebandWindow + 0x8000;
  constexpr auto kNctlReadWrite = kAxBasebandWindow + 0x8080;
  if (!proxy.set32(kAxBasebandWindow + 0x0c60, 3) ||
      !proxy.set32(kAxBasebandWindow + 0x0c6c, 1) ||
      !proxy.set32(kAxBasebandWindow + 0x58ac, bit(27)) ||
      !proxy.write32(kNctlConfig, 8)) {
    return failure(error, "could not clock and release the RF calibration controller");
  }
  const auto deadline = std::chrono::steady_clock::now() + 20ms;
  std::uint32_t status = 0;
  do {
    if (!proxy.write32(kNctlReadWrite, 4)) return failure(error, "NCTL interface write failed");
    std::this_thread::sleep_for(1us);
    status = proxy.read32(kNctlReadWrite);
    if (proxy.failed() || rtw89_regs::invalid_phy_read(status)) break;
    if (status == 4) {
      if (!load_ax_phy_table(proxy, table, 0x8004, error)) {
        error = "RF NCTL: " + error;
        return false;
      }
      // rtw8851b_nctl_post_defs, from rtw8851b_rfk_table.c. Values are masked
      // and shifted here so update() can apply them directly.
      struct Setting { std::uint32_t offset, mask, value; };
      constexpr std::array<Setting, 17> kNctlPost{{
          {0x5864, 0x18000000, 0x18000000}, {0x7864, 0x18000000, 0x18000000},
          {0x030c, 0xff000000, 0x13000000}, {0x032c, 0xffff0000, 0x00410000},
          {0x12b8, bit(28), bit(28)}, {0x2008, 0x01ffffff, 0x000fffff},
          {0x0c60, 3, 3}, {0x0c6c, 1, 1}, {0x58ac, bit(27), bit(27)}, {0x78ac, bit(27), bit(27)},
          {0x0730, 0x3800, 0x3800}, {0x2730, 0x3800, 0x3800}, {0x0c7c, 0x00e00000, 0x00200000},
          {0x58c0, 0x0001ffff, 0}, {0x78c0, 0x0001ffff, 0},
          {0x58fc, 0x3f000000, 0}, {0x78fc, 0x3f000000, 0}}};
      for (const auto &setting : kNctlPost) {
        if (!update(proxy, kAxBasebandWindow + setting.offset, setting.mask, setting.value))
          return failure(error, "NCTL post-initialization failed");
      }
      return true;
    }
  } while (std::chrono::steady_clock::now() < deadline);
  std::ostringstream detail;
  detail << "RTL8851BE NCTL interface did not acknowledge the clock/reset sequence: 0x" << std::hex << status;
  error = detail.str();
  return false;
}

constexpr std::uint32_t kRfSerialStatus = kAxBasebandWindow + 0x174c;
constexpr std::uint32_t kRfSerialBusy = bit(24) | bit(25);
constexpr std::uint32_t kRfDataMask = 0xfffff;
constexpr std::uint32_t kRfDirectSelect = bit(16);
constexpr std::uint32_t kRfModeMask = 0xf0000;

void wait_rf_register(std::chrono::microseconds delay) {
  // A Windows timer sleep can round a microsecond delay to a whole tick.
  const auto until = std::chrono::steady_clock::now() + delay;
  while (std::chrono::steady_clock::now() < until) {}
}

std::optional<std::uint32_t> read_rf_a(RegProxy &proxy, std::uint8_t address) {
  using namespace std::chrono_literals;
  constexpr std::uint32_t kRfReadAddress = kAxBasebandWindow + 0x0378;
  constexpr std::uint32_t kReadDone = bit(26);
  std::uint32_t status = 0;
  if (!poll(proxy, kRfSerialStatus, kRfSerialBusy, 0, std::chrono::steady_clock::now() + 20ms, status, 0ms) ||
      !update(proxy, kRfReadAddress, 0x7ff, address)) {
    return std::nullopt;
  }
  wait_rf_register(2us);
  if (!poll(proxy, kRfSerialStatus, kReadDone | kRfSerialBusy, kReadDone,
            std::chrono::steady_clock::now() + 20ms, status, 0ms)) return std::nullopt;
  const auto value = status & kRfDataMask;
  if (value == kRfDataMask) return std::nullopt;
  return value;
}

bool write_rf_a(RegProxy &proxy, std::uint32_t address, std::uint32_t value,
                std::uint32_t mask = kRfDataMask) {
  using namespace std::chrono_literals;
  const auto rf_offset = address & 0xffu;
  if (address & kRfDirectSelect) {
    // RTL8851B has one direct RF window, at BB offset 0xe000.
    const bool written = update(proxy, kAxBasebandWindow + 0xe000 + 4 * rf_offset, mask, value);
    wait_rf_register(1us);
    return written;
  }
  constexpr auto kSerialWrite = kAxBasebandWindow + 0x0370;
  constexpr auto kSerialWriteMask = kAxBasebandWindow + 0x0374;
  const bool masked = mask != kRfDataMask;
  std::uint32_t status = 0;
  return poll(proxy, kRfSerialStatus, kRfSerialBusy, 0,
              std::chrono::steady_clock::now() + 20ms, status, 0ms) &&
         (!masked || update(proxy, kSerialWriteMask, kRfDataMask, mask)) &&
         proxy.write32(kSerialWrite, (masked ? bit(31) : 0) | (rf_offset << 20) | (value & mask));
}

bool program_radio_a(RegProxy &proxy, std::span<const ElmRegister> table, std::string &error) {
  constexpr std::array kDelaysUs{1, 5, 50, 1000, 5000, 50000};
  const auto is_delay = [](std::uint32_t address) { return address >= 0xf9 && address <= 0xfe; };
  for (const auto &[address, data] : table) {
    if (!is_delay(address) && ((address & ~0x100ffu) != 0 || data > kRfDataMask))
      return failure(error, "RF path A table contains an invalid register or data value");
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  for (const auto &[address, data] : table) {
    if (std::chrono::steady_clock::now() >= deadline)
      return failure(error, "RF path A table programming timed out");
    if (is_delay(address)) {
      std::this_thread::sleep_for(std::chrono::microseconds(kDelaysUs[address - 0xf9]));
    } else if (!write_rf_a(proxy, address, data)) {
      std::ostringstream detail;
      detail << "RTL8851BE RF path A write failed at 0x" << std::hex << address;
      error = detail.str();
      return false;
    }
  }
  const auto mode = read_rf_a(proxy, 0); // RR_MOD
  const auto reset = read_rf_a(proxy, 5); // RR_RSV1
  const auto channel = read_rf_a(proxy, 0x18); // RR_CFGCH
  if (!mode || !reset || (*reset & 1) != 1 || !channel || (*channel & 0xff) == 0) {
    std::ostringstream detail;
    detail << "RTL8851BE RF path A table readback: mode=0x" << std::hex
           << mode.value_or(0xffffffff) << " reset=0x" << reset.value_or(0xffffffff)
           << " channel=0x" << channel.value_or(0xffffffff);
    error = detail.str();
    return false;
  }
  return true;
}

bool wait_rf_a(RegProxy &proxy, std::uint8_t address, std::uint32_t mask,
               std::uint32_t expected, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  do {
    const auto status = read_rf_a(proxy, address);
    if (!status) return false;
    if ((*status & mask) == expected) return true;
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

bool calibrate_rf_aack(RegProxy &proxy, std::string &error) {
  using namespace std::chrono_literals;
  // rtw8851b_aack(): calibrate the synthesizer's oscillator bias.
  constexpr std::uint8_t kMode = 0, kReset = 5, kLockTrigger = 0xd3;
  constexpr std::uint8_t kAack = 0xca, kAackStatus = 0xd0, kVci = 0xb3, kVco = 0xb2, kBias = 0xc9;
  const auto mode = read_rf_a(proxy, kMode);
  const auto reset = read_rf_a(proxy, kReset);
  const auto lock_trigger = read_rf_a(proxy, kLockTrigger);
  if (!mode || !reset || !lock_trigger) return failure(error, "could not save RF state before oscillator calibration");
  const bool prepared = write_rf_a(proxy, kMode, 0x30000, kRfModeMask) &&
                        write_rf_a(proxy, kReset, 0) && write_rf_a(proxy, kLockTrigger, 0, bit(4));
  bool calibrated = false;
  for (unsigned attempt = 0; prepared && !calibrated && attempt < 4; ++attempt) {
    if (!write_rf_a(proxy, kAack, 0x8201e) || !write_rf_a(proxy, kAack, 0x8201f)) break;
    wait_rf_register(100us);
    const bool done = wait_rf_a(proxy, kAackStatus, bit(16), bit(16), 20ms);
    if (!write_rf_a(proxy, kVci, bit(7), bit(7))) break;
    bool valid_bias = true;
    for (std::uint32_t i = 0; i < 4; ++i) {
      const bool selected = write_rf_a(proxy, kVco, i << 8, 3u << 8);
      const auto reading = selected ? read_rf_a(proxy, kBias) : std::nullopt;
      valid_bias &= reading && (*reading & 0x1f) != 0;
    }
    const bool vci_off = write_rf_a(proxy, kVci, 0, bit(7));
    calibrated = done && valid_bias && vci_off;
  }
  const bool vci_off = write_rf_a(proxy, kVci, 0, bit(7));
  const bool reset_restored = write_rf_a(proxy, kReset, *reset);
  const bool trigger_restored = write_rf_a(proxy, kLockTrigger, *lock_trigger);
  const bool mode_restored = write_rf_a(proxy, kMode, *mode);
  if (!vci_off || !reset_restored || !trigger_restored || !mode_restored)
    return failure(error, "could not restore RF state after oscillator calibration");
  return calibrated || failure(error, "oscillator calibration did not produce four valid bias readings");
}

bool calibrate_rf_rck(RegProxy &proxy, std::string &error) {
  using namespace std::chrono_literals;
  // RTL8851B _rck(): run the receiver RC calibration and save the result.
  // Keep the original RF mode and reset bit so a failed probe can power down.
  constexpr std::uint8_t kMode = 0x00, kReset = 0x05, kRckControl = 0x1b, kRckStatus = 0x1c;
  constexpr auto kRxMode = 0x30000u;
  const auto mode = read_rf_a(proxy, kMode);
  const auto reset = read_rf_a(proxy, kReset);
  if (!mode || !reset) return failure(error, "could not save RF state before receiver RC calibration");
  const bool started = write_rf_a(proxy, kReset, 0, bit(0)) &&
                       write_rf_a(proxy, kMode, kRxMode, kRfModeMask) &&
                       write_rf_a(proxy, kRckControl, 0x240);
  const bool done = started && wait_rf_a(proxy, kRckStatus, bit(3), bit(3), 20ms);
  const auto result = done ? read_rf_a(proxy, kRckControl) : std::nullopt;
  const bool saved = result && write_rf_a(proxy, kRckControl, (*result >> 10) & 0x1f);
  const bool reset_restored = write_rf_a(proxy, kReset, *reset);
  const bool mode_restored = write_rf_a(proxy, kMode, *mode);
  if (!reset_restored || !mode_restored) return failure(error, "could not restore RF state after receiver RC calibration");
  if (!saved) return failure(error, "receiver RC calibration did not complete");
  const auto readback = read_rf_a(proxy, kRckControl);
  if (!readback || (*readback & 0x1f) != ((*result >> 10) & 0x1f))
    return failure(error, "receiver RC calibration result did not read back");
  return true;
}

bool apply_rx_dc(RegProxy &proxy, std::uint32_t offsets) {
  constexpr std::uint8_t kLutGate = 0xee, kLutAddress = 0x33, kLutData = 0x3f;
  const bool written = write_rf_a(proxy, kLutGate, bit(6), bit(6)) &&
                       write_rf_a(proxy, kLutAddress, 3) && write_rf_a(proxy, kLutData, offsets);
  return write_rf_a(proxy, kLutGate, 0, bit(6)) && written;
}

bool calibrate_rx_dc(RegProxy &proxy, std::string &error, std::uint32_t *saved_offsets = nullptr) {
  using namespace std::chrono_literals;
  // RTL8851B _rx_dck(), _set_rx_dck(), and _rxbb_ofst_swap().
  constexpr std::uint8_t kMode = 0, kReset = 5, kDcI = 0x92, kDcQ = 0x93;
  constexpr auto kRxMode = 3u;
  const auto mode = read_rf_a(proxy, kMode);
  const auto reset = read_rf_a(proxy, kReset);
  if (!mode || !reset) return failure(error, "could not save RF state before RX DC calibration");
  const bool started = write_rf_a(proxy, kReset, 0, bit(0)) &&
                       write_rf_a(proxy, kMode, kRxMode << 16, kRfModeMask) &&
                       write_rf_a(proxy, kDcI, 0, bit(0)) && write_rf_a(proxy, kDcI, bit(0), bit(0));
  const bool done = started && wait_rf_a(proxy, kDcI, bit(8), bit(8), 20ms);
  const bool trigger_cleared = write_rf_a(proxy, kDcI, 0, bit(0));
  const auto offset_i = done ? read_rf_a(proxy, kDcI) : std::nullopt;
  const auto offset_q = done ? read_rf_a(proxy, kDcQ) : std::nullopt;
  const auto offsets = ((offset_q.value_or(0) >> 16) & 0xf) << 4 | ((offset_i.value_or(0) >> 16) & 0xf);
  const bool wrote_lut = offset_i && offset_q && apply_rx_dc(proxy, offsets);
  const bool reset_restored = write_rf_a(proxy, kReset, *reset);
  const bool mode_restored = write_rf_a(proxy, kMode, *mode);
  if (!trigger_cleared || !reset_restored || !mode_restored)
    return failure(error, "could not restore RF state after RX DC calibration");
  if (!wrote_lut) return failure(error, "RX DC calibration did not complete or save its offsets");
  if (saved_offsets) *saved_offsets = offsets;
  return true;
}

bool apply_factory_rf_trims(RegProxy &proxy, const Rtl8851bePhycap &phycap, std::string &error) {
  // rtw8851b_power_trim(): thermal sensor offset and PA bias from board eFuse.
  if (phycap.thermal_trim) {
    constexpr std::uint8_t kThermal = 0x43;
    const auto raw = std::uint32_t{*phycap.thermal_trim};
    const auto value = (((raw & 1) << 3) | ((raw & 0x1f) >> 1)) << 16;
    if (!write_rf_a(proxy, kThermal, value, 0xf0000))
      return failure(error, "could not program the factory thermal trim");
    const auto readback = read_rf_a(proxy, kThermal);
    if (!readback || (*readback & 0xf0000) != value)
      return failure(error, "factory thermal trim readback did not match");
  }
  if (phycap.pa_bias_trim) {
    constexpr std::uint8_t kPaBias = 0x60;
    const auto value = std::uint32_t{*phycap.pa_bias_trim} << 12;
    if (!write_rf_a(proxy, kPaBias, value, 0xff000))
      return failure(error, "could not program the factory PA bias trim");
    const auto readback = read_rf_a(proxy, kPaBias);
    if (!readback || (*readback & 0xff000) != value)
      return failure(error, "factory PA bias trim readback did not match");
  }
  return true;
}

struct PassiveChannel {
  std::uint32_t number, sco, index, gain_band;
  std::size_t subband, ofdm_offset;
  bool is_2ghz;
};
// Channels 116 and 6 were observed on the stock driver. Only use the
// coupled CMAC gates on AWDL channels with RF TX and host TX DMA held off.
constexpr PassiveChannel kPassive5G{116, 47, 0x38, 2, 3, 3, false};
constexpr PassiveChannel kPassive2G{6, 108, 6, 0, 0, 1, true};
constexpr PassiveChannel kStation9{9, 107, 9, 0, 0, 1, true};
constexpr PassiveChannel kAwdl5G{44, 50, 0x24, 1, 1, 2, false};

bool tune_passive_rf_channel(RegProxy &proxy, const PassiveChannel &channel, std::string &error) {
  using namespace std::chrono_literals;
  // The caller keeps the CMAC transmit and receive gates closed while tuning.
  // RTL8851B _ch_setting(), _set_s0_arfc18(), and _bw_setting().
  constexpr std::uint8_t kChannelConfig = 0x18, kLdo = 0xb1, kLpf = 0xb7, kSynth = 0xc5, kLockStrobe = 0xcf;
  constexpr std::uint32_t kDirectChannel = kRfDirectSelect | kChannelConfig;
  constexpr auto kChannelMask = 0xffu | (3u << 8) | bit(12) | bit(13) | bit(14) | bit(15) | (3u << 16);
  constexpr auto kTuningFields = 0xffu | (3u << 8) | (3u << 10) | (3u << 16);
  const auto channel_config = channel.number | bit(12) | (channel.is_2ghz ? 0 : bit(8) | bit(16));
  constexpr auto kBandwidthMask = (3u << 10) | bit(12) | bit(13) | bit(14) | bit(15);
  constexpr auto k20Mhz = (3u << 10) | bit(12);
  const auto ldo = read_rf_a(proxy, kLdo);
  const auto analog_before = read_rf_a(proxy, kChannelConfig);
  if (!ldo || !analog_before) return failure(error, "RF channel test could not save the LDO and channel registers");
  const auto channel_value = (*analog_before & ~kChannelMask) | channel_config;
  const auto tune_serial = [&]() {
    const bool tuned = write_rf_a(proxy, kLdo, bit(6), 7u << 6) &&
                       write_rf_a(proxy, kChannelConfig, channel_value) &&
                       wait_rf_a(proxy, kLpf, bit(8), 0, 20ms);
    return write_rf_a(proxy, kLdo, *ldo) && tuned;
  };
  if (!tune_serial()) {
    return failure(error, "passive RF channel synthesizer setup failed");
  }
  const auto locked = [&]() { return wait_rf_a(proxy, kSynth, bit(15), bit(15), 20ms); };
  if (!locked()) {
    constexpr std::uint8_t kDivider = 0xd5;
    if (!write_rf_a(proxy, kDivider, bit(8), bit(8)) || !write_rf_a(proxy, kDivider, 0, bit(6)) ||
        !write_rf_a(proxy, kDivider, bit(6), bit(6)) || !write_rf_a(proxy, kDivider, 0, bit(8))) {
      return failure(error, "RF synthesizer divider reset failed");
    }
    if (!locked()) {
      constexpr std::uint8_t kLockTrigger = 0xd3;
      const bool retriggered = write_rf_a(proxy, kLockTrigger, bit(8), bit(8)) && tune_serial();
      if (!write_rf_a(proxy, kLockTrigger, 0, bit(8)) || !retriggered || !locked())
        return failure(error, "RF synthesizer did not lock on the passive test channel");
    }
  }
  const auto analog_channel = read_rf_a(proxy, kChannelConfig);
  if (!analog_channel || !write_rf_a(proxy, kDirectChannel, channel_config, kChannelMask) ||
      !write_rf_a(proxy, kLockStrobe, 0, bit(0)) || !write_rf_a(proxy, kLockStrobe, bit(0), bit(0)) ||
      !write_rf_a(proxy, kChannelConfig, (*analog_channel & ~kBandwidthMask) | k20Mhz) ||
      !write_rf_a(proxy, kDirectChannel, k20Mhz, kBandwidthMask)) {
    return failure(error, "passive RF channel bandwidth setup failed");
  }
  const auto rf_channel = read_rf_a(proxy, kChannelConfig);
  const auto direct_channel = proxy.read32(kAxBasebandWindow + 0xe000 + 4 * kChannelConfig);
  const auto expected = (channel_config | k20Mhz) & kTuningFields;
  if (!rf_channel || (*rf_channel & kTuningFields) != expected ||
      (direct_channel & kTuningFields) != expected || proxy.failed()) {
    std::ostringstream detail;
    detail << "RTL8851BE RF channel " << channel.number << " readback: serial=0x"
           << std::hex << rf_channel.value_or(0xffffffff)
           << " direct=0x" << direct_channel << " expected (tuning fields)=0x" << expected;
    error = detail.str();
    return false;
  }
  if (!locked()) return failure(error, "RF synthesizer lost lock after bandwidth setup");
  // _set_rxbb_bw(): load the 20 MHz receive filter in the RF LUT.
  constexpr std::uint8_t kLutGate = 0xee, kLutAddress = 0x33, kLutData = 0x3f;
  const bool rx_bandwidth = write_rf_a(proxy, kLutGate, bit(2), bit(2)) &&
                            write_rf_a(proxy, kLutAddress, 0x12, 0x1f) &&
                            write_rf_a(proxy, kLutData, 0x1b, 0x3f);
  const bool lut_closed = write_rf_a(proxy, kLutGate, 0, bit(2));
  return (rx_bandwidth && lut_closed) || failure(error, "20 MHz receiver bandwidth LUT setup failed");
}

bool configure_receive_adc(RegProxy &proxy, std::uint8_t adc_td, std::string &error) {
  // rtw8851b_bw_setting(): ADC tuning common to all channel widths.
  constexpr auto kRxAdc = kAxBasebandWindow + 0xc0d8;
  constexpr auto kAdcBandwidthMask = 0x1e0u;
  const auto bandwidth = adc_td == 0x11 ? 5u : adc_td == 0x09 ? 3u : 4u;
  const auto setting = bandwidth << 5;
  if (!update(proxy, kRxAdc, kAdcBandwidthMask, setting) ||
      (proxy.read32(kRxAdc) & kAdcBandwidthMask) != setting || proxy.failed()) {
    return failure(error, "receive ADC trim readback did not match");
  }
  return true;
}

bool configure_2g_sampling(RegProxy &proxy, const PassiveChannel &channel, std::string &error) {
  const bool ch9 = channel.number == 9;
  return (update(proxy, kAxBasebandWindow + 0x23b0, 0x7ffff, ch9 ? 0x1d79c : 0x1d4b9) &&
          update(proxy, kAxBasebandWindow + 0x23b4, 0x7ffff, ch9 ? 0x28877 : 0x285d2)) ||
         failure(error, "Barker and CCK sampling offsets could not be configured");
}

bool configure_passive_baseband(RegProxy &proxy, const PassiveChannel &channel, std::string &error,
                                bool retuning = false) {
  using namespace std::chrono_literals;
  // RTL8851B 20 MHz channel, ADC, and CCK band settings.
  const auto cck = channel.is_2ghz;
  struct Setting { std::uint32_t offset, mask, value; bool band_dependent = false; };
  const std::array<Setting, 21> settings{{
      {0x4738, bit(17) | bit(19) | bit(22), cck ? bit(17) : 0u, true},
      {0x49c0, 0xc3ffc07f, (1u << 18) | (1u << 14) | channel.sco, true},
      {0x49c4, 0x7f0f, 1}, {0x4420, bit(31), 0},
      {0x2344, bit(31), cck ? 0u : bit(31), true}, {0x0c80, bit(31), cck ? 0u : bit(31), true},
      {0x0700, bit(5), cck ? bit(5) : 0u, true},
      {0x0c6c, bit(21), 0}, {0xc0c4, 0x003e0000, 15u << 17}, {0xc0e8, 0xffff0000, 10u << 16},
      {0xc0d4, 0x0c007f80, (2u << 26) | (2u << 11) | (8u << 7)},
      {0xc0ec, 0x00ff6000, (3u << 16) | (2u << 13)}, {0xc0e4, 0x30, 2u << 4},
      {0xc0f0, bit(16), 0}, {0x12a0, 0xff800000, 0x92u << 23},
      {0x0d18, 0x00600300, 0}, {0x0d80, 0x0381ffc0, 4u << 6}, {0x09a4, 0x1c, 0},
      {0x0734, 0x00ff0000, channel.index << 16, true},
      {0x20fc, 0xff000000, 0}, {0x0c3c, bit(9), 0}}};
  for (const auto &setting : settings) {
    if (retuning && !setting.band_dependent) continue;
    if (!update(proxy, kAxBasebandWindow + setting.offset, setting.mask, setting.value))
      return failure(error, "passive channel baseband setup failed");
  }
  if (cck && !configure_2g_sampling(proxy, channel, error)) return false;
  constexpr auto kSiDisable = kAxBasebandWindow + 0x1200;
  constexpr auto kBasebandReset = kAxBasebandWindow + 0x0704;
  if (!proxy.set32(kSiDisable, 7u << 28))
    return failure(error, "passive channel baseband reset could not start");
  wait_rf_register(1us);
  const bool reset = proxy.set32(kBasebandReset, bit(1)) && proxy.clear32(kBasebandReset, bit(1));
  const bool si_enabled = proxy.clear32(kSiDisable, 7u << 28);
  const bool released = proxy.set32(kBasebandReset, bit(1));
  if (!reset || !si_enabled || !released ||
      !proxy.clear8(0xc010, 3) || !proxy.write32(0xc088, 0) ||
      !update(proxy, 0xc628, 0x13, cck ? 0x10 : 3)) {
    return failure(error, "passive channel baseband reset or CMAC bandwidth setup failed");
  }
  return true;
}

bool configure_rfe_gpio(RegProxy &proxy, std::uint8_t rfe, std::string &error) {
  // rtw8851b_bb_gpio_init() for path A, then rtw8851b_rfe_gpio().
  if (!update(proxy, kAxBasebandWindow + 0x5868, 0xffff00e6, 0xa9a90002) ||
      !proxy.write32(kAxBasebandWindow + 0x5880, 0x77777777) ||
      !proxy.write32(kAxBasebandWindow + 0x5884, 0x77777777) ||
      !proxy.write32(kAxBasebandWindow + 0x0334, 0xffffffff) ||
      !proxy.write32(kAxBasebandWindow + 0x0338, 0) ||
      !proxy.write32(kAxBasebandWindow + 0x033c, 0) ||
      !proxy.write32(kAxBasebandWindow + 0x0340, 0)) {
    return failure(error, "could not configure the path A antenna switch");
  }
  if (rfe <= 50 && rfe % 3 == 2 &&
      (!update(proxy, kAxBasebandWindow + 0x5890, bit(16) | bit(17), bit(16)) ||
       !update(proxy, kAxBasebandWindow + 0x5888, 0xff, 0x88) ||
       !proxy.write8(kEeskPinmux, 0x88))) {
    return failure(error, "could not route the board's antenna-select GPIOs");
  }
  return true;
}

struct RxGainBaseline {
  std::uint32_t rpl0, rpl1, compensation, ofdm;
};

bool configure_receive_gain(RegProxy &proxy, std::span<const ElmRegister> table,
                            const Rtl8851beCalibration &calibration, const PassiveChannel &channel,
                            const RxGainBaseline &baseline, std::string &error) {
  // Firmware BB gain element, path A and the band of the selected channel.
  // rtw89_phy_config_bb_gain_ax() splits packed gain and power offset bytes.
  const auto read_record = [&](std::uint32_t id) -> std::optional<std::uint32_t> {
    const auto entry = std::ranges::find(table, id | (channel.gain_band << 16), &ElmRegister::address);
    if (entry == table.end()) return std::nullopt;
    return entry->data;
  };
  const auto lna0 = read_record(0), lna4 = read_record(1);
  const auto tia = read_record(2), rpl20 = read_record(0x01000000);
  const auto rpl40 = read_record(0x01000010), rpl40_partial = read_record(0x01000011);
  if (!lna0 || !lna4 || !tia || !rpl20 || !rpl40 || !rpl40_partial)
    return failure(error, "firmware is missing receive gain records for the selected band on path A");

  const auto set_bb = [&](std::uint32_t addr, std::uint32_t mask, std::uint32_t value) {
    return update(proxy, kAxBasebandWindow + addr, mask, value & mask);
  };
  // rtw8851b_set_gain_error(), LNA gain points 0–6 and the two TIA points.
  if (!set_bb(channel.is_2ghz ? 0x4678 : 0x45dc, 0xffff0000, *lna0 << 16) ||
      !set_bb(channel.is_2ghz ? 0x467c : 0x4660, 0xffffffff, (*lna0 >> 16) | (*lna4 << 16)) ||
      !set_bb(channel.is_2ghz ? 0x4680 : 0x4664, 0xffff00ff, ((*lna4 >> 16) & 0xff) | (*tia << 16))) {
    return failure(error, "could not configure receive LNA and TIA gain points");
  }
  // rtw8851b_set_gain_offset() uses the original baseband values on every switch.
  const auto compensation = calibration.phycap.gain_compensation[channel.subband];
  const auto ofdm_gain = calibration.rx_gain[channel.ofdm_offset];
  if (!set_bb(0x4acc, 0xff, compensation ? static_cast<std::uint8_t>(*compensation * 4) : baseline.compensation)) {
    return failure(error, "could not apply the board receive gain compensation");
  }
  if (ofdm_gain) {
    const auto base0 = static_cast<std::int8_t>(baseline.rpl0 & 0xff);
    const auto base1 = static_cast<std::int8_t>(baseline.rpl1 & 0xff);
    const int offset = -*ofdm_gain;
    const auto encode = [](int value) { return static_cast<std::uint8_t>(std::clamp(value, -128, 127)); };
    if (proxy.failed() ||
        !set_bb(0x4694, 0xff0000, std::uint32_t{encode(-(offset * 4 + (base0 >> 2)))} << 16) ||
        !set_bb(0x49b0, 0xff, encode(offset * 16 + base0)) ||
        !set_bb(0x4a00, 0xff, encode(offset * 16 + base1))) {
      return failure(error, "could not apply the board OFDM receive gain offsets");
    }
  } else if (!set_bb(0x4694, 0xff0000, baseline.ofdm) ||
             !set_bb(0x49b0, 0xff, baseline.rpl0) || !set_bb(0x4a00, 0xff, baseline.rpl1)) {
    return failure(error, "could not restore the baseband OFDM receive gain offsets");
  }
  const auto rpl = ((*rpl20 & 0xff) << 8) | ((*rpl40 & 0xff) << 16) | ((*rpl40_partial & 0xff) << 24);
  if (!set_bb(0x49b0, 0xffffff00, rpl) || !set_bb(0x4a00, 0xffffff00, rpl) ||
      !set_bb(0x472c, 7u << 24, 6u << 24) || !set_bb(0x473c, bit(9), bit(9)) ||
      !set_bb(0x46a8, 31u << 10, 31u << 10)) {
    return failure(error, "could not initialize receive gain and RSSI compensation");
  }
  return true;
}

bool calibrate_receive_adc_dc(RegProxy &proxy, std::string &error) {
  using namespace std::chrono_literals;
  // The DRCK/ADDCK receive portion of rtw8851b_rfk.c _dac_cal().
  constexpr auto kDrck = kAxBasebandWindow + 0xc0c4;
  constexpr auto kDrckLatch = kAxBasebandWindow + 0xc094;
  constexpr auto kDrckResult = kAxBasebandWindow + 0xc0c8;
  constexpr auto kAddck = kAxBasebandWindow + 0xc0f4;
  constexpr auto kAddckReload = kAxBasebandWindow + 0xc0f8;
  constexpr auto kAddckResult = kAxBasebandWindow + 0xc0fc;
  std::uint32_t result = 0;
  const bool drck_done = proxy.set32(kDrck, bit(9) | bit(6)) &&
                         poll(proxy, kDrckResult, bit(3), bit(3), 20ms, result);
  const bool drck_stopped = proxy.clear32(kDrck, bit(6));
  if (!drck_done || !drck_stopped || !proxy.set32(kDrckLatch, bit(9)))
    return failure(error, "digital receiver RC calibration did not complete");
  wait_rf_register(1us);
  if (!proxy.clear32(kDrckLatch, bit(9))) return failure(error, "digital receiver RC latch did not clear");
  result = proxy.read32(kDrckResult);
  if (proxy.failed() || !update(proxy, kDrck, bit(9) | 0x1f, (result >> 10) & 0x1f))
    return failure(error, "could not apply the digital receiver RC value");

  const auto mode = read_rf_a(proxy, 0);
  const auto reset = read_rf_a(proxy, 5);
  if (!mode || !reset) return failure(error, "could not save RF state before ADC DC calibration");
  const bool prepared = proxy.clear32(kAddckReload, 3u << 28) &&
                        proxy.clear32(kAxBasebandWindow + 0xc210, bit(0)) &&
                        proxy.clear32(kAxBasebandWindow + 0xc224, bit(0)) &&
                        write_rf_a(proxy, 0, 0x337e1) && write_rf_a(proxy, 5, 0, bit(0)) &&
                        proxy.set32(kAddck, bit(2)) && proxy.set32(kAddck, bit(4)) &&
                        proxy.clear32(kAddck, bit(4));
  wait_rf_register(1us);
  const bool measured = prepared && update(proxy, kAddck, 3u << 8, bit(8)) &&
                        poll(proxy, kAddckResult, bit(0), bit(0), 20ms, result);
  const bool addck_stopped = proxy.clear32(kAddck, bit(2) | (3u << 8));
  const auto offsets = measured && addck_stopped ? proxy.read32(kAddckResult) : 0;
  const bool saved = measured && addck_stopped && !proxy.failed() &&
                     update(proxy, kAddckReload, 0x3fffff00, ((offsets & 0xfffff) << 8) | (3u << 28));
  const bool reset_restored = write_rf_a(proxy, 5, *reset);
  const bool mode_restored = write_rf_a(proxy, 0, *mode);
  if (!reset_restored || !mode_restored) return failure(error, "could not restore RF state after ADC DC calibration");
  return saved || failure(error, "ADC DC calibration did not complete or reload its offsets");
}

struct BbField {
  std::uint32_t offset, mask, value;
};

bool write_bb_fields(RegProxy &proxy, std::initializer_list<BbField> fields) {
  for (const auto &[offset, mask, value] : fields) {
    if (!update(proxy, kAxBasebandWindow + offset, mask, (value << std::countr_zero(mask)) & mask))
      return false;
  }
  return true;
}

bool read_dac_coefficients(RegProxy &proxy, unsigned iq) {
  constexpr std::array<std::uint32_t, 2> kSelect{0xc000, 0xc020};
  constexpr std::array<std::uint32_t, 2> kTapResult{0xc05c, 0xc080};
  constexpr std::array<std::uint32_t, 2> kBiasResult{0xc048, 0xc06c};
  constexpr std::array<std::uint32_t, 2> kDcResult{0xc060, 0xc084};
  const auto control = kAxBasebandWindow + 0xc210 + iq * 0x14;
  std::array<std::uint32_t, 4> taps{};
  for (unsigned tap = 0; tap < 16; ++tap) {
    if (!write_bb_fields(proxy, {{kSelect[iq], 0x1e, tap}})) return false;
    const auto value = proxy.read32(kAxBasebandWindow + kTapResult[iq]);
    if (proxy.failed() || rtw89_regs::invalid_phy_read(value)) return false;
    taps[3 - tap / 4] |= (value >> 24) << ((tap % 4) * 8);
  }
  const auto bias = proxy.read32(kAxBasebandWindow + kBiasResult[iq]);
  const auto dc = proxy.read32(kAxBasebandWindow + kDcResult[iq]);
  if (proxy.failed() || rtw89_regs::invalid_phy_read(bias) || rtw89_regs::invalid_phy_read(dc) ||
      !write_bb_fields(proxy, {{0xc004, bit(17), 1}, {0xc024, bit(17), 1}})) return false;
  for (unsigned i = 0; i < taps.size(); ++i) {
    if (!proxy.write32(control - 16 + i * 4, taps[i])) return false;
  }
  const auto initial_dc = static_cast<std::uint8_t>((dc >> 24) + 24);
  return proxy.write32(control, (((bias >> 2) & 0x3ff) << 22) | (std::uint32_t{initial_dc} << 14) | 1u);
}

bool calibrate_dac_dc(RegProxy &proxy, std::string &error) {
  using namespace std::chrono_literals;
  // RTL8851B _dack_s0() and _new_dadck(). These are internal converter
  // calibrations. The probe keeps CMAC TX/RX and frame DMA stopped.
  const auto mode = read_rf_a(proxy, 0);
  const auto reset = read_rf_a(proxy, 5);
  if (!mode || !reset) return failure(error, "could not save RF state before DAC calibration");
  if (!write_rf_a(proxy, 5, 0, bit(0)) || !write_rf_a(proxy, 0, 0x40001) ||
      !write_bb_fields(proxy, {{0x12a0, bit(15), 1}, {0x12a0, 0x7000, 3}, {0x12b8, bit(30), 1},
                               {0x030c, bit(28), 1}, {0x032c, bit(31), 0}, {0xc000, bit(17), 0},
                               {0xc000, bit(17), 1}, {0xc004, bit(0), 1}})) {
    return failure(error, "could not start the internal DAC calibration");
  }
  const auto completed = [&]() {
    const auto deadline = std::chrono::steady_clock::now() + 20ms;
    do {
      const auto p0 = proxy.read32(kAxBasebandWindow + 0xc040);
      const auto p1 = proxy.read32(kAxBasebandWindow + 0xc064);
      const auto p2 = proxy.read32(kAxBasebandWindow + 0xc05c);
      const auto p3 = proxy.read32(kAxBasebandWindow + 0xc080);
      if (proxy.failed() || rtw89_regs::invalid_phy_read(p0) || rtw89_regs::invalid_phy_read(p1) ||
          rtw89_regs::invalid_phy_read(p2) || rtw89_regs::invalid_phy_read(p3)) return false;
      if ((p0 & p1 & bit(31)) && (p2 & p3 & bit(2))) return true;
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
  }();
  const bool reset_measurement = write_bb_fields(proxy, {{0xc004, bit(0), 0}, {0x12a0, bit(15), 0},
                                                         {0x12a0, 0x7000, 7}});
  const bool reload = completed && reset_measurement && read_dac_coefficients(proxy, 0) &&
                      read_dac_coefficients(proxy, 1);
  const bool debug_off = write_bb_fields(proxy, {{0x12b8, bit(30), 0}});
  bool corrected = false;
  if (reload && debug_off &&
      write_bb_fields(proxy, {{0xc210, 0x003fc000, 0x80}, {0xc224, 0x003fc000, 0x80},
                              {0xc0f8, 0x30000000, 3}, {0x12b8, bit(30), 1}, {0x030c, 0x1f000000, 0x1f},
                              {0x032c, 0xc0000000, 0}, {0x032c, bit(22), 0}, {0x032c, bit(22), 1},
                              {0x032c, bit(16), 0}, {0x032c, bit(20), 1}, {0x030c, 0x0f000000, 3},
                              {0xc0f4, bit(2), 0}, {0xc0f4, bit(4), 0}, {0xc0f4, bit(11), 1},
                              {0xc0f4, bit(11), 0}})) {
    wait_rf_register(1us);
    constexpr auto kResult = kAxBasebandWindow + 0xc0fc;
    std::uint32_t status = 0;
    if (write_bb_fields(proxy, {{0xc0f4, 0x300, 1}}) && poll(proxy, kResult, 1, 1, 20ms, status) &&
        write_bb_fields(proxy, {{0xc0f4, bit(10), 0}})) {
      const auto i_result = proxy.read32(kResult);
      if (write_bb_fields(proxy, {{0xc0f4, bit(10), 1}})) {
        const auto q_result = proxy.read32(kResult);
        const auto correction = [](std::uint32_t raw) {
          const int dc = static_cast<int>((raw >> 4) & 0xfff);
          return static_cast<std::uint8_t>(0x80 - (dc >= 0x800 ? dc - 0x1000 : dc) * 6);
        };
        corrected = !proxy.failed() && write_bb_fields(proxy, {{0xc210, 0x003fc000, correction(i_result)},
                                                              {0xc224, 0x003fc000, correction(q_result)}});
      }
    }
  }
  const bool bb_restored = write_bb_fields(proxy, {{0x032c, bit(16), 1}, {0x032c, bit(20), 0},
                                                 {0x030c, 0x1f000000, 0xc}, {0x032c, 0xc0000000, 1},
                                                 {0x12b8, bit(30), 0}});
  const bool rf_reset_restored = write_rf_a(proxy, 5, *reset);
  const bool rf_mode_restored = write_rf_a(proxy, 0, *mode);
  if (!bb_restored || !rf_reset_restored || !rf_mode_restored)
    return failure(error, "could not restore receive mode after DAC calibration");
  return corrected || failure(error, "DAC calibration did not complete or reload coefficients");
}

bool apply_crystal_trim(RegProxy &proxy, std::uint8_t crystal, std::string &error) {
  constexpr auto kCrystalControl = 0x028cu; // RTL8851B R_AX_XTAL_ON_CTRL3
  constexpr auto kCrystalMask = 0x7f7fu;
  const auto value = std::uint32_t{crystal} & 0x7fu;
  const auto trim = value | (value << 8);
  const auto before = proxy.read32(kCrystalControl);
  if (proxy.failed() || !update(proxy, kCrystalControl, kCrystalMask, trim) ||
      (proxy.read32(kCrystalControl) & kCrystalMask) != trim || proxy.failed()) {
    return failure(error, "factory crystal capacitance did not read back");
  }
  std::printf("Crystal capacitance XI/XO: %u/%u -> %u/%u.\n", before & 0x7f, (before >> 8) & 0x7f, value, value);
  return true;
}

bool enable_bb_rf(RegProxy &proxy, std::string &error) {
  if (!proxy.set8(kSysFunc, kBasebandResetRelease) ||
      !proxy.set32(kRfControl, kRfAfeDigital) || !proxy.clear32(kRfControl, kRfAfeDigital) ||
      !proxy.set32(kRfControl, kRfAfeDigital) ||
      !program_xtal(proxy, {{kXtalRfPath0, 0xff, 0xc7}, {kXtalRfPath1, 0xff, 0xc7}}) ||
      !proxy.write8(0x8040, 0x0e)) {
    return failure(error, "baseband and RF enable failed");
  }
  return true;
}

bool reset_bb_rf_for_tables(RegProxy &proxy, std::string &error) {
  // Reset both PHY clock domains immediately before loading the tables.
  // Keep the receive interface clocked and the CMAC transmit gate closed.
  if (!update(proxy, kCmac, kCmacTxRx, kCmacRx | kForceCmacRegisterClock) ||
      !proxy.clear32(kRfControl, kRfAfeDigital) ||
      !proxy.clear8(kSysFunc, kBasebandResetRelease) ||
      !program_xtal(proxy, {{kXtalRfPath0, kXtalRfPowerMask, 0}, {kXtalRfPath1, kXtalRfPowerMask, 0}})) {
    return failure(error, "baseband and RF reset before table load failed");
  }
  return enable_bb_rf(proxy, error);
}

bool start_rx_pcie(RegProxy &proxy, std::string &error) {
  // Match the RTL8852BE handoff: open PCIe RX after MAC setup and
  // before programming the PHY. The normal TX queues stay stopped.
  if (!proxy.clear32(kPcieInit, kTxHciEnable) ||
      !proxy.clear32(kPcieStop, kStopPcieIo | kStopRxq | kStopRpq | kStopWritePointerDma) ||
      !proxy.set32(kPcieInit, kRxHciEnable)) {
    return failure(error, "could not start the AX receive queues before PHY setup");
  }
  std::printf("PCIe RX enabled before PHY tables: INIT=0x%08x STOP=0x%08x.\n",
              proxy.read32(kPcieInit), proxy.read32(kPcieStop));
  return !proxy.failed();
}

enum class ReceiveSetup { Default, Sniffer, VendorRmac };

bool configure_management_receive(RegProxy &proxy, ReceiveSetup setup, std::string &error) {
  // Forward management frames with the CMAC TX gate closed.
  constexpr auto kManagementRx = 0x55555555u;
  constexpr auto kRxFilter = bit(2) | bit(3) | bit(10) | (3u << 24) | (3u << 16);
  constexpr auto kSnifferMode = bit(0);
  constexpr auto kStopRxIn = bit(11);
  constexpr auto kPpduStatus = 0xce40u;
  constexpr auto kPpduReport = bit(5) | bit(3) | bit(1) | bit(0);
  const bool vendor_rmac = setup == ReceiveSetup::VendorRmac;
  const auto rx_channel_enable = vendor_rmac ? 0x0fu : 1u;
  const auto filter = kRxFilter | (setup == ReceiveSetup::Default ? 0u : kSnifferMode);
  const auto deadlock_timeout = static_cast<std::uint16_t>((32u << 8) | (15u << 4) | (vendor_rmac ? bit(1) : 0u));
  constexpr auto kEdccaReportSelect = kAxBasebandWindow + 0x20cc;
  if (!proxy.clear32(0x8920, bit(0)) || // Permit the DMAC header receive path.
      !proxy.write32(0xce24, 0) || !proxy.write32(0xce2c, 0) ||
      !proxy.write32(0xce28, kManagementRx) || !proxy.write32(0xce20, filter) ||
      !proxy.write16(0xce04, 0x6f) || !update(proxy, 0xce00, kStopRxIn | 0xf, rx_channel_enable) ||
      !proxy.write32(kPpduStatus, kPpduReport) || !update(proxy, 0x9c18, 3, 1) ||
      !proxy.write16(0xce02, deadlock_timeout) ||
      !proxy.clear8(0xc804, 0x3f) ||
      !proxy.clear32(kEdccaReportSelect, 7)) {
    return failure(error, "passive management receive filter setup failed");
  }
  if (vendor_rmac && (!update(proxy, 0xceec, 0x3fu << 16, 0x30u << 16) || !proxy.set8(0xce3c, 1u << 2))) {
    return failure(error, "vendor RMAC receive timeout and BA settings failed");
  }
  return true;
}

bool sample_passive_rx(RegProxy &proxy, const AxRxBuffers &rx_buffers, const PassiveChannel &channel,
                       const char *label, std::string &error, ReceiveSetup setup = ReceiveSetup::Default,
                       std::uint32_t cmac_gates = kCmacRx) {
  using namespace std::chrono_literals;
  constexpr auto kDleEmpty = 0x8434u;
  constexpr auto kRmacState = 0xcef0u;
  constexpr auto kEdccaReport = kAxBasebandWindow + 0x173c;
  const bool vendor_rmac = setup == ReceiveSetup::VendorRmac;
  const auto rcr_before = proxy.read16(0xce00);
  const auto rx_time_before = proxy.read32(0xceec);
  const auto ba_before = proxy.read8(0xce3c);
  if (!configure_management_receive(proxy, setup, error)) return false;
  constexpr std::uint8_t kRadioMode = 0;
  constexpr std::uint32_t kRadioReceive = 0x30000;
  const auto rf_mode_before = read_rf_a(proxy, kRadioMode);
  if (!rf_mode_before || !write_rf_a(proxy, kRadioMode, kRadioReceive, kRfModeMask))
    return failure(error, "could not select receive mode before opening passive RXQ");
  auto read_index = proxy.read16(kRxqIndex) & 0xfffu;
  if (proxy.failed() || read_index >= kRtl8851beRxEntries ||
      !update(proxy, kCmac, kCmacTxRx, cmac_gates)) {
    return failure(error, "passive RXQ could not open");
  }
  unsigned completions = 0, beacons = 0, actions = 0, awdl_actions = 0, ppdu_reports = 0;
  // rtw89_phy_pmac_stat_reset(): explicitly enable and reset the BB
  // counters. A zero from a disabled counter is not a receive measurement.
  constexpr auto kPmacCounterControl = kAxBasebandWindow + 0x0730;
  constexpr auto kOfdmCca = kAxBasebandWindow + 0x1a24;
  constexpr auto kLegacyCrc = kAxBasebandWindow + 0x1a64;
  constexpr auto kCckCrc = kAxBasebandWindow + 0x1714;
  constexpr auto kOfdmTx = kAxBasebandWindow + 0x1a40;
  constexpr auto kOfdmSearchFail = kAxBasebandWindow + 0x1a20;
  constexpr auto kOfdmBreak = kAxBasebandWindow + 0x1a08;
  const bool counters_enabled = proxy.set32(kPmacCounterControl, bit(1) | bit(0)) &&
                                proxy.clear32(kPmacCounterControl, bit(0)) &&
                                (proxy.read32(kPmacCounterControl) & bit(1)) != 0;
  if (!counters_enabled) {
    proxy.clear32(kCmac, kCmacTxRx);
    stop_pcie_dma(proxy);
    return failure(error, "could not enable the baseband receive counters");
  }
  const auto cca_before = proxy.read16(kOfdmCca);
  const auto crc_before = proxy.read32(kLegacyCrc);
  const auto cck_before = proxy.read16(kCckCrc);
  const auto tx_before = proxy.read16(kOfdmTx);
  const auto search_before = proxy.read32(kOfdmSearchFail) >> 16;
  const auto break_before = proxy.read32(kOfdmBreak) >> 16;
  const auto rf_mode_during = read_rf_a(proxy, kRadioMode);
  const auto adc_fifo = proxy.read32(kAxBasebandWindow + 0x20fc);
  const auto cmac = proxy.read32(kCmac);
  const auto pcie = proxy.read32(kPcieInit);
  const auto rmac_before = proxy.read32(kRmacState);
  const auto dle_before = proxy.read32(kDleEmpty);
  auto dle_always_empty = dle_before;
  unsigned rmac_state_changes = 0;
  bool valid_indices = true;
  const auto deadline = std::chrono::steady_clock::now() + (cmac_gates == kCmacTxRx ? 5s : 2s);
  auto next_energy_sample = std::chrono::steady_clock::now();
  unsigned energy_min = 255;
  unsigned energy_max = 0;
  unsigned edcca_busy = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    if (std::chrono::steady_clock::now() >= next_energy_sample) {
      const auto energy = proxy.read32(kEdccaReport);
      const auto primary = (energy >> 16) & 0xff;
      energy_min = (std::min)(energy_min, primary);
      energy_max = (std::max)(energy_max, primary);
      edcca_busy += (energy & bit(6)) != 0;
      dle_always_empty &= proxy.read32(kDleEmpty);
      rmac_state_changes += proxy.read32(kRmacState) != rmac_before;
      next_energy_sample += 20ms;
    }
    const auto hardware_index = (proxy.read32(kRxqIndex) >> 16) & 0xfff;
    if (proxy.failed() || hardware_index >= kRtl8851beRxEntries) {
      valid_indices = false;
      break;
    }
    if (hardware_index == read_index) {
      std::this_thread::sleep_for(1ms);
      continue;
    }
    ++completions;
    std::atomic_thread_fence(std::memory_order_acquire);
    const auto frame = parse_ax_rx_packet({rx_buffers[read_index].va, kRxBufferSize});
    if (frame && frame->type == RxPktType::PpduStat) ++ppdu_reports;
    if (frame && frame->type == RxPktType::Wifi && !frame->crc_or_icv_error && frame->payload.size() >= 24) {
      const auto frame_control = frame->payload[0];
      beacons += frame_control == 0x80;
      actions += frame_control == 0xd0;
      awdl_actions += is_awdl_action(frame->payload);
    }
    read_index = (read_index + 1) % kRtl8851beRxEntries;
    if (!proxy.write16(kRxqIndex, static_cast<std::uint16_t>(read_index))) {
      valid_indices = false;
      break;
    }
  }
  const auto cca_after = proxy.read16(kOfdmCca);
  const auto crc_after = proxy.read32(kLegacyCrc);
  const auto cck_after = proxy.read16(kCckCrc);
  const auto tx_after = proxy.read16(kOfdmTx);
  const auto search_after = proxy.read32(kOfdmSearchFail) >> 16;
  const auto break_after = proxy.read32(kOfdmBreak) >> 16;
  const auto rmac_error = proxy.read32(0xcef4);
  const auto phy_interface_error = proxy.read32(0xccfc);
  const auto rx_dma_error = proxy.read32(0xc800);
  const auto host_dispatch_error = proxy.read32(0x8808);
  const auto dmac_error = proxy.read32(0x8524);
  const auto rx_dma_info = proxy.read32(0xc814);
  const auto rx_control = proxy.read16(0xce00);
  const auto rx_time_after = proxy.read32(0xceec);
  const auto rx_indices = proxy.read32(kRxqIndex);
  const auto report_indices = proxy.read32(kRpqIndex);
  const bool receiver_closed = proxy.clear32(kCmac, kCmacTxRx);
  const bool timing_restored = !vendor_rmac ||
      (proxy.write32(0xceec, rx_time_before) && proxy.write8(0xce3c, ba_before));
  const bool rf_mode_restored = write_rf_a(proxy, kRadioMode, *rf_mode_before, kRfModeMask);
  if (!valid_indices || !receiver_closed || !timing_restored || !rf_mode_during || !rf_mode_restored)
    return failure(error, "passive RXQ did not complete or stop cleanly");
  std::printf("Passive RX channel %u (%s): %u DMA completions, %u valid beacons, %u valid action frames, %u PPDU reports.\n",
              channel.number, label, completions, beacons, actions, ppdu_reports);
  std::printf("AWDL action frames on channel %u: %u.\n", channel.number, awdl_actions);
  std::printf("Enabled baseband counters: %u OFDM CCA, %u legacy CRC OK, %u legacy CRC errors, %u CCK CRC OK, %u OFDM transmissions.\n",
              static_cast<unsigned>(static_cast<std::uint16_t>(cca_after - cca_before)),
              static_cast<unsigned>(static_cast<std::uint16_t>(crc_after - crc_before)),
              static_cast<unsigned>(static_cast<std::uint16_t>((crc_after >> 16) - (crc_before >> 16))),
              static_cast<unsigned>(static_cast<std::uint16_t>(cck_after - cck_before)),
              static_cast<unsigned>(static_cast<std::uint16_t>(tx_after - tx_before)));
  std::printf("Receive state: RF mode 0x%05x -> 0x%05x, ADC FIFO 0x%08x, CMAC 0x%08x, PCIe 0x%08x.\n",
              *rf_mode_before, *rf_mode_during, adc_fifo, cmac, pcie);
  std::printf("EDCCA primary power register range %u to %u, busy samples %u.\n", energy_min, energy_max, edcca_busy);
  std::printf("OFDM search failures %u, receive aborts %u.\n",
              static_cast<unsigned>(static_cast<std::uint16_t>(search_after - search_before)),
              static_cast<unsigned>(static_cast<std::uint16_t>(break_after - break_before)));
  std::printf("RX delivery: PHY interface ISR=0x%08x RMAC ISR=0x%08x RXDMA ISR=0x%08x host dispatcher ISR=0x%08x RXDMA info=0x%08x.\n",
              phy_interface_error, rmac_error, rx_dma_error, host_dispatch_error, rx_dma_info);
  std::printf("RX control 0x%04x to 0x%04x; RXQ indices 0x%08x, RPQ indices 0x%08x.\n",
              static_cast<unsigned>(rcr_before), static_cast<unsigned>(rx_control), rx_indices, report_indices);
  std::printf("Receive pipeline: RMAC state=0x%08x (%u differing samples), DLE empty=0x%08x (always 0x%08x), DMAC ISR=0x%08x.\n",
              rmac_before, rmac_state_changes, dle_before, dle_always_empty, dmac_error);
  if (vendor_rmac) std::printf("RMAC interface timeout register 0x%08x -> 0x%08x.\n", rx_time_before, rx_time_after);
  return true;
}

struct AxFirmwareRings;
using AxWifiRx = std::function<void(const AxRxPacket &)>;
bool run_ax_tx_loopback(RegProxy &proxy, const AxFirmwareRings &rings, std::string &error);
using AxBandSwitch = std::function<bool(const PassiveChannel &)>;
bool apply_jp_power(RegProxy &proxy, const Rtl8851beCalibration &calibration,
                    const PassiveChannel &channel, std::string &error, bool announce = true);
bool run_ax_jp_tx_probe(RegProxy &proxy, const AxFirmwareRings &rings,
                       const Rtl8851beCalibration &calibration, std::string &error);
bool run_ax_jp_radio_link(RegProxy &proxy, const AxFirmwareRings &rings, std::uint8_t channel,
                         std::string &error, const std::atomic_bool *service_stop,
                         const StaConfig *station_config, const AxBandSwitch &switch_band);
bool set_ax_awdl_identity(RegProxy &proxy, const AxFirmwareRings &rings, const MacAddress &address,
                         std::uint8_t sequence, std::string &error, mac::NetType receive_mode,
                         const AxWifiRx &on_wifi_rx);
bool set_ax_cam(RegProxy &proxy, const AxFirmwareRings &rings, const std::array<uint8_t, 60> &cam,
                std::uint8_t sequence, std::string &error, const AxWifiRx &on_wifi_rx);
bool send_ax_runtime_command(RegProxy &proxy, const AxFirmwareRings &rings, uint32_t command,
                             std::span<const uint8_t> payload, uint8_t sequence, std::string &error,
                             const AxWifiRx &on_wifi_rx);
bool configure_ax_responses(RegProxy &proxy, mac::NetType mode, std::string &error);

bool sample_with_wlan_rx_grant(RegProxy &proxy, const AxRxBuffers &rx_buffer, const PassiveChannel &channel,
                               const AxFirmwareRings &rings, const Rtl8851beCalibration &calibration, Rtl8851beRun run,
                               std::string &error, const std::atomic_bool *service_stop = nullptr,
                               const StaConfig *station_config = nullptr, const AxBandSwitch &switch_band = {}) {
  using namespace std::chrono_literals;
  // RTL8851B uses rtw89_mac_cfg_gnt(), which accesses the coexistence
  // controller indirectly. All TX DMA channels remain disabled.
  constexpr auto kControl = 0xdaf0u, kWriteData = 0xdaf4u, kReadData = 0xdaf8u;
  constexpr auto kReady = bit(29);
  constexpr auto kPathGrantRegister = 0x38u;
  constexpr auto kDirectionGrantRegister = 0x3cu;
  constexpr auto kPathGrant = bit(13) | bit(12) | bit(9) | bit(8);
  constexpr auto kWlanRxGrant = bit(7) | bit(6);
  constexpr auto kWlanTxGrantValue = bit(5);
  constexpr auto kWlanTxGrantOverride = bit(4);
  std::uint32_t status = 0;
  const auto ready = [&] { return poll(proxy, kControl, kReady, kReady, 50ms, status); };
  const auto read_grant = [&](std::uint32_t reg) -> std::optional<std::uint32_t> {
    if (!ready() || !proxy.write32(kControl, 0x800f0000 | reg) || !ready()) return std::nullopt;
    const auto val = proxy.read32(kReadData);
    if (proxy.failed() || rtw89_regs::invalid_phy_read(val)) return std::nullopt;
    return val;
  };
  const auto write_grant = [&](std::uint32_t reg, std::uint32_t value) {
    return ready() && proxy.write32(kWriteData, value) &&
           proxy.write32(kControl, 0xc00f0000 | reg) && ready();
  };
  const auto original_path = read_grant(kPathGrantRegister);
  const auto original_direction = read_grant(kDirectionGrantRegister);
  if (!original_path || !original_direction) return failure(error, "could not read the RTL8851B coexistence grants");
  // The Windows RTL8852BE backend configures both grant registers. Allow
  // receive explicitly here while forcing the transmit grant off.
  const auto path = *original_path | kPathGrant;
  const auto direction = (*original_direction & ~kWlanTxGrantValue) | kWlanRxGrant | kWlanTxGrantOverride;
  const bool verified = write_grant(kDirectionGrantRegister, direction) &&
                        read_grant(kDirectionGrantRegister) == direction &&
                        write_grant(kPathGrantRegister, path) && read_grant(kPathGrantRegister) == path;
  if (verified) {
    std::printf("Coexistence grants: path 0x%08x -> 0x%08x; direction 0x%08x -> 0x%08x.\n",
                *original_path, path, *original_direction, direction);
  }
  bool sampled = verified && sample_passive_rx(proxy, rx_buffer, channel, "WLAN receive grant", error);
  if (sampled && (channel.number == 6 || channel.number == 9 || channel.number == 44)) {
    constexpr auto kTxDmaStops = kStopAllDma & ~(kStopPcieIo | kStopWritePointerDma | kStopRxq | kStopRpq);
    const bool tx_blocked = (proxy.read32(kPcieStop) & kTxDmaStops) == kTxDmaStops &&
                            (proxy.read32(kPcieInit) & kTxHciEnable) == 0 &&
                            read_grant(kDirectionGrantRegister) == direction;
    // Check whether the two CMAC gates are coupled while both the RF
    // transmit grant and all host transmit DMA channels are held off.
    sampled = tx_blocked && sample_passive_rx(proxy, rx_buffer, channel, "both CMAC gates; RF TX denied",
                                               error, ReceiveSetup::Default, kCmacTxRx);
    if (!tx_blocked) failure(error, "could not verify the transmit interlocks for the CMAC comparison");
  }
  if (sampled && channel.number == 6 && run == Rtl8851beRun::Diagnostics) {
    sampled = read_grant(kDirectionGrantRegister) == direction
                  ? run_ax_tx_loopback(proxy, rings, error)
                  : failure(error, "could not verify RF transmit is denied before MAC loopback");
  }
  if (sampled && run != Rtl8851beRun::Diagnostics &&
      (channel.number == 6 || channel.number == 9 || channel.number == 44)) {
    const auto air_grant = direction | kWlanTxGrantValue;
    sampled = apply_jp_power(proxy, calibration, channel, error);
    if (sampled) {
      sampled = write_grant(kDirectionGrantRegister, air_grant) &&
                read_grant(kDirectionGrantRegister) == air_grant;
      if (sampled) {
        const auto awdl_channel = channel.number == 9
            ? (run == Rtl8851beRun::JapanIndoorRadioLink ? kAwdl5G.number : kPassive2G.number) : channel.number;
        sampled = run != Rtl8851beRun::JapanTx
            ? run_ax_jp_radio_link(proxy, rings, static_cast<uint8_t>(awdl_channel),
                                   error, service_stop, station_config, switch_band)
            : run_ax_jp_tx_probe(proxy, rings, calibration, error);
      }
      else failure(error, "could not verify the WLAN transmit grant for the JP probe");
    }
  }
  const bool cmac_closed = proxy.clear32(kCmac, kCmacTxRx);
  if (!cmac_closed) return failure(error, "could not close CMAC gates before restoring coexistence grants");
  const bool path_restored = write_grant(kPathGrantRegister, *original_path) &&
                             read_grant(kPathGrantRegister) == original_path;
  const bool direction_restored = write_grant(kDirectionGrantRegister, *original_direction) &&
                                  read_grant(kDirectionGrantRegister) == original_direction;
  if (!path_restored || !direction_restored) return failure(error, "could not restore the coexistence grants");
  if (!verified) return failure(error, "WLAN coexistence grant did not read back");
  return sampled;
}
bool sample_with_unassociated_detector(RegProxy &proxy, const AxRxBuffers &rx_buffer,
                                       const PassiveChannel &channel, std::string &error) {
  // Linux DIG reset uses PD_low_bd=0 and disables spatial-reuse threshold
  // selection until a station is associated. Do not change TX/EDCCA policy.
  constexpr auto kDetector = kAxBasebandWindow + 0x4860;
  constexpr auto kDetectorMask = bit(30) | (0x1fu << 6);
  const auto previous = proxy.read32(kDetector);
  if (proxy.failed() || !proxy.clear32(kDetector, kDetectorMask))
    return failure(error, "could not configure the unassociated packet detector");
  std::printf("Channel %u packet detector initial register 0x%08x.\n", channel.number, previous);
  const bool sampled = sample_passive_rx(proxy, rx_buffer, channel, "unassociated detector", error);
  const bool restored = update(proxy, kDetector, kDetectorMask, previous & kDetectorMask);
  if (!restored) return failure(error, "could not restore the prior packet detector threshold");
  return sampled;
}

bool sample_with_receive_port(RegProxy &proxy, const AxRxBuffers &rx_buffer,
                              const PassiveChannel &channel, std::string &error) {
  constexpr auto kPort0 = 0xc400u;
  constexpr auto kPortEnable = bit(2);
  constexpr auto kPortTxOrBssidFilter = bit(12) | bit(9) | bit(4);
  const auto previous = proxy.read32(kPort0);
  if (proxy.failed() || !update(proxy, kPort0, kPortTxOrBssidFilter, kPortEnable) ||
      (proxy.read32(kPort0) & (kPortTxOrBssidFilter | kPortEnable)) != kPortEnable) {
    return failure(error, "receive-only port 0 did not initialize");
  }
  const bool sampled = sample_passive_rx(proxy, rx_buffer, channel, "sniffer with port 0", error, ReceiveSetup::Sniffer);
  if (!proxy.write32(kPort0, previous)) return failure(error, "could not restore port 0");
  return sampled;
}

bool upload_rf_register_pages(RegProxy &proxy, const AxFirmwareRings &rings, std::uint16_t &slot,
                              std::span<const ElmRegister> table, std::string &error);

bool probe_rf_controller(RegProxy &proxy, const AxFirmwareRings &rings, std::uint16_t &tx_slot,
                         std::span<const std::uint8_t> baseband_table,
                         std::span<const std::uint8_t> nctl_table,
                         std::span<const ElmRegister> radio, std::span<const ElmRegister> gain,
                         const Rtl8851beCalibration &calibration,
                         const AxRxBuffers &rx_buffer, std::string &error, Rtl8851beRun run,
                         const std::atomic_bool *service_stop, const StaConfig *station_config) {
  if (!stop_pcie_dma(proxy) || !proxy.clear32(kCmac, kCmacTxRx))
    return failure(error, "could not disable frame I/O before RF controller setup");
  const bool initialized = configure_management_receive(proxy, ReceiveSetup::Default, error) &&
        start_rx_pcie(proxy, error) && reset_bb_rf_for_tables(proxy, error) &&
        load_ax_phy_table(proxy, baseband_table, 0x4020, error) &&
        configure_rfe_gpio(proxy, calibration.rfe_type, error) && program_radio_a(proxy, radio, error) &&
        upload_rf_register_pages(proxy, rings, tx_slot, radio, error) &&
        initialize_nctl(proxy, nctl_table, error) &&
        configure_receive_adc(proxy, calibration.phycap.adc_td, error) && calibrate_rf_aack(proxy, error) &&
        calibrate_rf_rck(proxy, error) &&
        apply_factory_rf_trims(proxy, calibration.phycap, error) &&
        apply_crystal_trim(proxy, calibration.crystal_capacitance, error) &&
        calibrate_receive_adc_dc(proxy, error) && calibrate_dac_dc(proxy, error);
  const RxGainBaseline baseline{proxy.read32(kAxBasebandWindow + 0x49b0),
                                proxy.read32(kAxBasebandWindow + 0x4a00),
                                proxy.read32(kAxBasebandWindow + 0x4acc),
                                proxy.read32(kAxBasebandWindow + 0x4694)};
  const auto tune_channel = [&](const PassiveChannel &channel, bool retuning = false) {
    return configure_passive_baseband(proxy, channel, error, retuning) &&
           tune_passive_rf_channel(proxy, channel, error) &&
           configure_receive_gain(proxy, gain, calibration, channel, baseline, error);
  };
  const auto configure_channel = [&](const PassiveChannel &channel) {
    return tune_channel(channel) && calibrate_rx_dc(proxy, error);
  };
  const bool indoor = run == Rtl8851beRun::JapanIndoorRadioLink;
  const auto &jp_channel = station_config && station_config->channel == 9 ? kStation9 :
                           indoor ? kAwdl5G : kPassive2G;
  const bool cross_band = indoor && jp_channel.number == 9;
  std::uint32_t offsets_2g = 0, offsets_5g = 0;
  const AxBandSwitch switch_band = [&](const PassiveChannel &channel) {
    return tune_channel(channel, true) &&
           (apply_rx_dc(proxy, channel.is_2ghz ? offsets_2g : offsets_5g) ||
            failure(error, "could not reload the destination band's RX DC calibration")) &&
           apply_jp_power(proxy, calibration, channel, error, false);
  };
  const bool ready = initialized && !proxy.failed() && (run != Rtl8851beRun::Diagnostics
      ? (cross_band ? tune_channel(kAwdl5G) && calibrate_rx_dc(proxy, error, &offsets_5g) &&
                      tune_channel(kStation9) && calibrate_rx_dc(proxy, error, &offsets_2g)
                    : configure_channel(jp_channel)) &&
        sample_with_wlan_rx_grant(proxy, rx_buffer, jp_channel, rings, calibration, run, error, service_stop,
                                  station_config, switch_band)
      :
        configure_channel(kPassive5G) &&
        sample_passive_rx(proxy, rx_buffer, kPassive5G, "normal grants", error) &&
        sample_with_unassociated_detector(proxy, rx_buffer, kPassive5G, error) && configure_channel(kPassive2G) &&
        sample_passive_rx(proxy, rx_buffer, kPassive2G, "normal grants", error) &&
        sample_with_unassociated_detector(proxy, rx_buffer, kPassive2G, error) &&
        sample_passive_rx(proxy, rx_buffer, kPassive2G, "sniffer filter", error, ReceiveSetup::Sniffer) &&
        sample_with_receive_port(proxy, rx_buffer, kPassive2G, error) &&
        sample_passive_rx(proxy, rx_buffer, kPassive2G, "RTL8852BE RMAC comparison", error, ReceiveSetup::VendorRmac) &&
        configure_channel(kAwdl5G) &&
        sample_with_wlan_rx_grant(proxy, rx_buffer, kAwdl5G, rings, calibration, run, error) &&
        configure_channel(kPassive2G) &&
        sample_with_wlan_rx_grant(proxy, rx_buffer, kPassive2G, rings, calibration, run, error));
  const bool receiver_closed = proxy.clear32(kCmac, kCmacTxRx);
  const bool rx_stopped = stop_pcie_dma(proxy);
  const bool clock_off = proxy.clear32(kRfControl, kRfAfeDigital);
  const bool bb_reset = proxy.clear8(kSysFunc, kBasebandResetRelease);
  const bool path0_off = program_xtal(proxy, {{kXtalRfPath0, kXtalRfPowerMask, 0}});
  const bool path1_off = program_xtal(proxy, {{kXtalRfPath1, kXtalRfPowerMask, 0}});
  if (!(receiver_closed && rx_stopped && clock_off && bb_reset && path0_off && path1_off)) {
    std::printf("AX RF shutdown status: CMAC=%d DMA=%d clock=%d BB=%d RF0=%d RF1=%d; DMA busy=0x%08x.\n",
                receiver_closed, rx_stopped, clock_off, bb_reset, path0_off, path1_off, proxy.read32(kPcieBusy));
    if (!error.empty()) error += "; ";
    error += "RTL8851BE RF front-end shutdown did not acknowledge";
    return false;
  }
  return ready;
}

bool release_download_rom(RegProxy &proxy, std::string &error) {
  if (!reset_wcpu(proxy)) return failure(error, "WCPU reset failed");
  for (const auto reg : {0x01f4u, 0x01f8u, 0x0160u, 0x0164u, 0x0168u, 0x016cu}) {
    if (!proxy.write32(reg, 0)) return failure(error, "WCPU mailbox initialization failed");
  }
  if (!proxy.set32(kSysClock, bit(14)) ||
      !update(proxy, kWcpuControl, kWcpuDownload | kWcpuH2cReady | kWcpuDownloadReady | kWcpuStatus, kWcpuDownload) ||
      !update(proxy, 0x0c00, 0x30000, 0x20000) || !proxy.clear16(0x01e6, 7) ||
      !proxy.set32(kPlatform, kWcpuEnable)) return failure(error, "WCPU release failed");
  std::uint32_t status = 0;
  if (!poll(proxy, kWcpuControl, kWcpuH2cReady, kWcpuH2cReady, std::chrono::milliseconds(400), status)) {
    return failure(error, "WCPU ROM did not acknowledge H2C");
  }
  return true;
}

bool update_gen1_mdio(RegProxy &proxy, std::uint8_t address, std::uint16_t mask, std::uint16_t value) {
  constexpr std::uint32_t kMdioConfig = 0x10a0;
  constexpr std::uint32_t kMdioWrite = 0x10a4;
  constexpr std::uint32_t kMdioRead = 0x10a6;
  constexpr std::uint16_t kReadRequest = 1u << 9;
  constexpr std::uint16_t kWriteRequest = 1u << 8;
  const auto command = static_cast<std::uint16_t>(address & 0x1f); // PCIe Gen1, page zero
  using namespace std::chrono_literals;
  std::uint32_t status = 0;
  if (!proxy.write16(kMdioConfig, command) || !proxy.set16(kMdioConfig, kReadRequest) ||
      !poll(proxy, kMdioConfig, kReadRequest, 0, 20ms, status)) return false;
  const auto current = proxy.read16(kMdioRead);
  return !proxy.failed() && proxy.write16(kMdioWrite, static_cast<std::uint16_t>((current & ~mask) | value)) &&
         proxy.write16(kMdioConfig, command) && proxy.set16(kMdioConfig, kWriteRequest) &&
         poll(proxy, kMdioConfig, kWriteRequest, 0, 20ms, status);
}

struct AxTxBufferDescriptor { std::uint16_t length, options; std::uint32_t address; };
static_assert(sizeof(AxTxBufferDescriptor) == 8 && offsetof(AxTxBufferDescriptor, address) == 4);

struct AxFirmwareRings {
  DmaBuf command;
  DmaBuf payload;
  DmaBuf frame_wd;
  DmaBuf frame_payload;
  std::array<DmaBuf, 6> frame_tx;
  std::array<DmaBuf, 2> rx;
  std::array<AxRxBuffers, 2> rx_buffers;

  bool allocate(DmaPool &pool) {
    command = pool.alloc_page();
    payload = pool.alloc_page();
    frame_wd = pool.alloc_page();
    frame_payload = pool.alloc_page();
    if (!command || !payload || !frame_wd || !frame_payload) return false;
    for (auto &ring : frame_tx) {
      ring = pool.alloc_page();
      if (!ring) return false;
    }
    for (std::size_t i = 0; i < rx.size(); ++i) {
      auto &ring = rx[i];
      ring = pool.alloc_page();
      if (!ring) return false;
      for (std::uint16_t slot = 0; slot < kRtl8851beRxEntries; ++slot) {
        auto &buffer = rx_buffers[i][slot];
        buffer = pool.alloc_page();
        if (!buffer) return false;
        // AX RXBD has the same layout as TXBD, with buffer size and no LS bit.
        const AxTxBufferDescriptor descriptor{kRxBufferSize, 0, static_cast<std::uint32_t>(buffer.pa)};
        std::memcpy(ring.va + slot * sizeof(descriptor), &descriptor, sizeof(descriptor));
      }
    }
    return true;
  }
};

bool probe_ax_tx_frame(RegProxy &proxy, const AxFirmwareRings &rings, const LoopbackFrame &sample,
                       bool loopback, std::string &error) {
  using namespace std::chrono_literals;
  constexpr auto kMacLoopback = 0xcc20u;
  constexpr auto kScheduler = 0xc348u;
  constexpr auto kPort0 = 0xc400u;
  constexpr std::uint16_t kWdSequence = 1;
  constexpr std::uint8_t kOfdm6 = 4;
  const auto &frame = sample.mpdu;
  const bool management = (frame[0] & 0x0c) == 0;
  const auto queue = management ? TxQsel::B0Mgmt : TxQsel::Be0;
  const auto tx_index_reg = management ? 0x1078u : 0x1058u;
  const auto tx_stop = management ? bit(16) : bit(8);
  const auto scheduler_queue = static_cast<uint16_t>(management ? bit(8) : bit(0));
  const auto &tx_ring = rings.frame_tx[management ? 4 : 0];
  const auto &wd = rings.frame_wd;
  const auto &payload = rings.frame_payload;
  if (frame.size() > payload.size ||
      !fill_ax_frame_wd({wd.va, wd.size}, payload.pa, frame.size(), kWdSequence, 0, kOfdm6, queue, management ? 0 : 24)) {
    return failure(error, "could not encode the AX frame work descriptor");
  }
  const auto indices_before = proxy.read32(tx_index_reg);
  const auto tx_slot = indices_before & 0xfff;
  if (proxy.failed() || tx_slot >= kInactiveRingEntries || ((indices_before >> 16) & 0xfff) != tx_slot)
    return failure(error, "the AX TX ring was not idle before loopback");
  const auto next = static_cast<uint16_t>((tx_slot + 1) % kInactiveRingEntries);
  // The PHY remains tuned for the following receive checks, with RF TX
  // denied independently by the caller. Open only the selected frame queue.
  std::ranges::copy(frame, payload.va);
  const AxTxBufferDescriptor bd{static_cast<uint16_t>(kAxFrameWdSize), 0x4000, static_cast<uint32_t>(wd.pa)};
  std::memcpy(tx_ring.va + tx_slot * sizeof(bd), &bd, sizeof(bd));
  std::atomic_thread_fence(std::memory_order_release);
  constexpr auto kNoLinkWithoutBeacon = (3u << 10) | bit(12) | bit(9) | bit(4) | bit(3) | bit(1) | bit(0);
  const auto scheduler_before = proxy.read16(kScheduler);
  const auto port_before = proxy.read32(kPort0);
  const auto tx_before = proxy.read16(kAxBasebandWindow + 0x1a40);
  const bool started = !proxy.failed() &&
      configure_management_receive(proxy, ReceiveSetup::Sniffer, error) &&
      (management || proxy.write32(0xce2c, 0x55555555u)) &&
      update(proxy, 0x9408, 3, 0) && proxy.set32(0x9410, 0xfu << 24) &&
      update(proxy, 0x9414, 0xff00ff, (255u << 16) | 1u) &&
      update(proxy, kPort0, kNoLinkWithoutBeacon, bit(2)) &&
      proxy.write16(kScheduler, scheduler_queue) && update(proxy, kMacLoopback, 1, loopback ? 1u : 0u) &&
      (proxy.read32(kMacLoopback) & 1) == (loopback ? 1u : 0u) &&
      proxy.set32(kCmac, kCmacTxRx) && proxy.clear32(kPcieStop, tx_stop) &&
      proxy.set32(kPcieInit, kTxHciEnable) && proxy.write16(tx_index_reg, next);
  bool looped = false;
  unsigned responses = 0;
  std::optional<AxTxRelease> release;
  unsigned report_packets = 0, rx_packets = 0;
  const auto deadline = std::chrono::steady_clock::now() + 750ms;
  while (started && !proxy.failed() && std::chrono::steady_clock::now() < deadline &&
         (!release || (loopback ? !looped : responses == 0))) {
    for (std::size_t rx_queue = 0; rx_queue < rings.rx_buffers.size(); ++rx_queue) {
      const auto reg = rx_queue == 0 ? kRxqIndex : kRpqIndex;
      const auto indices = proxy.read32(reg);
      const auto host = indices & 0xfff;
      const auto producer = (indices >> 16) & 0xfff;
      if (host >= kRtl8851beRxEntries || producer >= kRtl8851beRxEntries || host == producer) continue;
      std::atomic_thread_fence(std::memory_order_acquire);
      const auto &buffer = rings.rx_buffers[rx_queue][host];
      const auto packet = parse_ax_rx_packet({buffer.va, buffer.size});
      if (packet && packet->type == RxPktType::TxRelHost) {
        ++report_packets;
        for (size_t offset = 0; offset + 4 <= packet->payload.size(); offset += 4) {
          const auto candidate = parse_ax_tx_release(packet->payload.subspan(offset, 4));
          if (candidate && candidate->sequence == kWdSequence && candidate->queue == queue)
            release = candidate;
        }
      }
      if (rx_queue == 0 && packet && packet->type == RxPktType::Wifi) {
        ++rx_packets;
        if (!loopback && !packet->crc_or_icv_error && packet->payload.size() >= 24 && packet->payload[0] == 0x50 &&
            std::ranges::equal(packet->payload.subspan(4, 6), std::span(frame).subspan(10, 6))) {
          ++responses;
        }
        if (loopback && !packet->crc_or_icv_error && packet->payload.size() >= frame.size() &&
            packet->payload[0] == frame[0] &&
            std::ranges::equal(packet->payload.subspan(4, 18), std::span(frame).subspan(4, 18)) &&
            std::ranges::equal(packet->payload.subspan(24, frame.size() - 24), std::span(frame).subspan(24))) {
          std::vector<uint8_t> wire;
          const bool appended = radiotap::append_ax_rx_wire({buffer.va, buffer.size}, true, 6, wire);
          std::span<const uint8_t> received;
          radiotap::TxParams params;
          // The AWDL pipe wraps both directions in radiotap. Check that the
          // AX RX record serializes without leaking its hardware FCS.
          looped = appended &&
                   radiotap::parse_tx_radiotap(std::span(wire).subspan(sizeof(radio_link_header)), received, params) &&
                   received.size() == frame.size();
        }
      }
      proxy.write16(reg, static_cast<uint16_t>((host + 1) % kRtl8851beRxEntries));
    }
    std::this_thread::sleep_for(100us);
  }
  const auto tx_index = proxy.read32(tx_index_reg);
  const auto tx_after = proxy.read16(kAxBasebandWindow + 0x1a40);
  const bool stopped = proxy.set32(kPcieStop, tx_stop) && proxy.clear32(kPcieInit, kTxHciEnable);
  const bool closed = proxy.clear32(kCmac, kCmacTxRx);
  const bool restored = proxy.clear32(kMacLoopback, 1) && proxy.write16(kScheduler, scheduler_before) &&
                        proxy.write32(kPort0, port_before);
  std::printf("AX TX %s (%.*s): index=0x%08x, release packets=%u status=%d, RX frames=%u, matched=%u, OFDM transmissions=%u, addressed probe responses=%u.\n",
              loopback ? "loopback" : "over-air probe",
              static_cast<int>(sample.name.size()), sample.name.data(), tx_index, report_packets,
              release ? static_cast<int>(release->status) : -1, rx_packets,
              static_cast<unsigned>(looped), static_cast<unsigned>(static_cast<uint16_t>(tx_after - tx_before)), responses);
  if (!(started && stopped && closed && restored)) return failure(error, "AX TX probe setup or cleanup failed");
  if (!release || release->status != 0 || (loopback ? !looped : responses == 0))
    return failure(error, loopback ? "AX TX loopback did not return a matching frame and successful release"
                                   : "AX over-air probe lacked a successful release or an addressed response");
  return true;
}

bool run_ax_tx_loopback(RegProxy &proxy, const AxFirmwareRings &rings, std::string &error) {
  const auto frames = build_loopback_frames();
  for (const auto &frame : std::span(frames).first(3)) {
    if (!probe_ax_tx_frame(proxy, rings, frame, true, error)) return false;
  }
  return true;
}

bool apply_jp_power(RegProxy &proxy, const Rtl8851beCalibration &calibration,
                    const PassiveChannel &channel, std::string &error, bool announce) {
  if (calibration.rfe_type != 2 || (channel.number != 6 && channel.number != 9 && channel.number != 44))
    return failure(error, "JP power profile requires RFE type 2 and channel 6, 9 or indoor channel 44");
  // rtw8851b_table.c, RFE type 2 and RTW89_MKK channels 6/9/44. Values in
  // the source tables use 0.25 dB units, the AX MAC needs 0.5 dB.
  // Limit this diagnostic to a conducted target of at most 8 dBm.
  constexpr std::uint8_t kProbeCap = 16;
  const auto mac_power = [=](std::uint8_t rf_power) { return std::min<std::uint8_t>(rf_power >> 1, kProbeCap); };
  const auto capped_rates = [&](std::uint32_t word) {
    std::uint32_t value = 0;
    for (unsigned shift = 0; shift < 32; shift += 8)
      value |= std::uint32_t{mac_power(static_cast<std::uint8_t>(word >> shift))} << shift;
    return value;
  };
  const auto table_write = [&](std::uint32_t addr, std::uint32_t value) {
    if (!announce && proxy.read32(addr) == value) return !proxy.failed();
    return proxy.write32(addr, value) && proxy.read32(addr) == value && !proxy.failed();
  };
  constexpr std::array<std::uint32_t, 7> kRates2g{
      0x50505050, 0x54585858, 0x44484c50, 0x50545858, 0x4044484c, 0x3034383c, 0x58585858};
  constexpr std::array<std::uint32_t, 7> kRates5g{
      0x50505050, 0x58585858, 0x484c5054, 0x54585858, 0x44484c50, 0x34383c40, 0x54585858};
  const auto &rates = channel.is_2ghz ? kRates2g : kRates5g;
  constexpr std::array<std::uint32_t, 8> kCckFlat{
      0x023d23ff, 0x0029b354, 0x000fc1c8, 0x00fdb053, 0x00f86f9a, 0x06faef92, 0x00fe5fcc, 0x00ffdff5};
  // A 20 MHz page only uses the first CCK, OFDM, MCS and RU entries.
  const std::array<std::uint32_t, 10> limits{
      channel.is_2ghz ? std::uint32_t{mac_power(68)} | (std::uint32_t{mac_power(76)} << 16) : 0u,
      std::uint32_t{mac_power(channel.is_2ghz ? 74 : 60)} |
          (std::uint32_t{mac_power(channel.is_2ghz ? 76 : 62)} << 16)};
  const std::array<std::uint32_t, 6> ru_limits{
      mac_power(channel.is_2ghz ? 44 : 26), 0, mac_power(channel.is_2ghz ? 52 : 36), 0,
      mac_power(channel.is_2ghz ? 64 : 48), 0};
  for (std::size_t i = 0; i < rates.size(); ++i) {
    if (!table_write(0xd2c0 + 4 * static_cast<std::uint32_t>(i), capped_rates(rates[i])))
      return failure(error, "AX JP by-rate power readback failed");
  }
  for (std::size_t i = 0; i < limits.size(); ++i) {
    if (!table_write(0xd2ec + 4 * static_cast<std::uint32_t>(i), limits[i]))
      return failure(error, "AX JP power limit readback failed");
  }
  for (std::size_t i = 0; i < ru_limits.size(); ++i) {
    if (!table_write(0xd33c + 4 * static_cast<std::uint32_t>(i), ru_limits[i]))
      return failure(error, "AX JP RU power limit readback failed");
  }
  for (std::size_t i = 0; channel.is_2ghz && i < kCckFlat.size(); ++i) {
    if (!table_write(kAxBasebandWindow + 0x2300 + 4 * static_cast<std::uint32_t>(i), kCckFlat[i]))
      return failure(error, "AX JP CCK shaping readback failed");
  }
  // rtw8851b_set_txpwr_ref(): path A, reference 0 dB for CCK and OFDM.
  constexpr auto kRef = ((0x12cu - (16u << 3)) << 18) | ((0x27u << 3) << 9);
  if (!update(proxy, 0xd200, 0x0ffffc00, 0) || !update(proxy, 0xd204, 0x000fffff, 0) ||
      !update(proxy, kAxBasebandWindow + 0x4494, 3u << 24, 0) ||
      !update(proxy, kAxBasebandWindow + 0x5804, 0x07ffffff, kRef) ||
      !update(proxy, kAxBasebandWindow + 0x5808, 0x07ffffff, kRef) ||
      (proxy.read32(kAxBasebandWindow + 0x5804) & 0x07ffffff) != kRef ||
      (proxy.read32(kAxBasebandWindow + 0x5808) & 0x07ffffff) != kRef || proxy.failed()) {
    return failure(error, "AX JP transmit power reference setup failed");
  }
  if (announce)
    std::printf("Applied RFE 2 / JP channel %u power tables and path-A reference; diagnostic target capped at 8 dBm.\n",
                channel.number);
  return true;
}

bool run_ax_jp_tx_probe(RegProxy &proxy, const AxFirmwareRings &rings,
                       const Rtl8851beCalibration &calibration, std::string &error) {
  constexpr MacAddress broadcast{0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  auto source = calibration.mac;
  source[0] = static_cast<uint8_t>((source[0] & 0xfe) | 2);
  source[5] ^= 0x80;
  const auto frame = build_probe_request(broadcast, source, "", Band::Ghz2, 1);
  return probe_ax_tx_frame(proxy, rings, {"JP channel 6 OFDM probe request", frame}, false, error);
}

bool retune_ax_2g(RegProxy &proxy, const PassiveChannel &channel, std::string &error) {
  // The two channels use the same JP power limits and board gain settings.
  // Keep the association, CAM and DMA rings; change only RF and BB tuning.
  if (!proxy.clear32(kCmac, kCmacTxRx) || !tune_passive_rf_channel(proxy, channel, error) ||
      !configure_2g_sampling(proxy, channel, error) ||
      !update(proxy, kAxBasebandWindow + 0x49c0, 0x7f, channel.sco) ||
      !update(proxy, kAxBasebandWindow + 0x0734, 0x00ff0000, channel.index << 16)) {
    if (error.empty()) error = "AX channel switch failed before re-enabling the radio";
    return false;
  }
  return proxy.set32(kCmac, kCmacTxRx) || failure(error, "AX channel switch could not reopen CMAC");
}

class AxStation final : public StaDevice {
public:
  using Configure = std::function<bool(const StaParams &, uint16_t, bool)>;
  using Transmit = std::function<bool(std::span<const uint8_t>, uint8_t)>;

  AxStation(Configure configure, Transmit transmit)
      : configure_(std::move(configure)), transmit_(std::move(transmit)) {}
  bool sta_join(const StaParams &params) override {
    ccmp_.clear();
    params_ = params;
    installed_ = configure_(params_, 0, true);
    return installed_;
  }
  bool sta_associated(uint16_t aid, uint8_t) override {
    return installed_ && configure_(params_, aid, true);
  }
  void sta_join_update(const StaParams &params) override { params_ = params; }
  bool sta_set_key(bool group, unsigned index, const uint8_t key[16]) override {
    return ccmp_.install(group, index, key);
  }
  bool sta_set_group_key(unsigned index, const uint8_t key[16], uint64_t receive_sequence) override {
    return ccmp_.install(true, index, key, receive_sequence);
  }
  bool sta_set_mfp(bool on) override { return !on; }
  bool sta_set_igtk(unsigned, const uint8_t[16], uint64_t) override { return false; }
  bool sta_rate_control() override { return false; }
  bool sta_tlc() const override { return false; }
  bool sta_add_rx_ba(unsigned, uint16_t, uint16_t) override { return false; }
  bool sta_remove_rx_ba(unsigned) override { return false; }
  int sta_transmit(const uint8_t *frame, size_t len, const TxRate &, bool encrypt) override {
    if (!installed_ || len < 24 || (!encrypt && (frame[1] & 0x40))) return -1;
    const auto type = frame[0] & 0x0cu;
    if (type != 0 && type != 8) return -1;
    const auto header = static_cast<uint8_t>(type == 8 ? (frame[0] & 0x80 ? 26 : 24) : 0);
    if (encrypt) {
      if (!ccmp_.seal({frame, len}, encrypted_)) return -1;
      return transmit_(encrypted_, header) ? 0 : -1;
    }
    return transmit_({frame, len}, header) ? 0 : -1;
  }
  void receive(WifiStation &station, std::span<const uint8_t> frame) {
    if (!(frame[1] & 0x40)) {
      station.on_frame({frame.data(), frame.size(), -127, params_.channel, 0, 0});
    } else if (std::ranges::equal(frame.subspan(10, 6), params_.bssid) &&
               ((frame[4] & 1) || std::ranges::equal(frame.subspan(4, 6), params_.addr))) {
      if (ccmp_.open(frame, decrypted_)) {
        ++protected_rx_ok_;
        station.on_frame({decrypted_.data(), decrypted_.size(), -127, params_.channel, 0,
                          kStaRxDecDone | kStaRxMicOk, true});
      } else {
        ++protected_rx_rejected_;
      }
    }
  }
  void sta_leave() override {
    if (installed_) configure_(params_, 0, false);
    installed_ = false;
    ccmp_.clear();
  }
  const StaParams &sta_params() const override { return params_; }
  bool notify_power_save(bool enabled) {
    std::array<uint8_t, 24> frame{};
    frame[0] = 0x48;
    frame[1] = enabled ? 0x11 : 0x01;
    std::ranges::copy(params_.bssid, frame.begin() + 4);
    std::ranges::copy(params_.addr, frame.begin() + 10);
    std::ranges::copy(params_.bssid, frame.begin() + 16);
    return installed_ && transmit_(frame, 24);
  }
  void log_receive_counts() const {
    std::printf("AX station protected RX: accepted=%u rejected=%u.\n", protected_rx_ok_, protected_rx_rejected_);
  }

private:
  Configure configure_;
  Transmit transmit_;
  StaParams params_{};
  bool installed_ = false;
  Rtl8851beStationCcmp ccmp_;
  std::vector<uint8_t> encrypted_;
  std::vector<uint8_t> decrypted_;
  unsigned protected_rx_ok_ = 0;
  unsigned protected_rx_rejected_ = 0;
};

bool run_ax_jp_radio_link(RegProxy &proxy, const AxFirmwareRings &rings, std::uint8_t channel,
                         std::string &error, const std::atomic_bool *service_stop,
                         const StaConfig *station_config, const AxBandSwitch &switch_band) {
  using namespace std::chrono_literals;
  constexpr auto kManagementStop = bit(16);
  constexpr auto kBestEffortStop = bit(8);
  constexpr std::uint16_t kWdSequence = 2;
  const auto deadline = std::chrono::steady_clock::now() + 195s;
  std::atomic_bool stop = false;
  const auto stopping = [&] {
    return stop.load() || (service_stop ? service_stop->load() : std::chrono::steady_clock::now() >= deadline);
  };
  PipeServer pipe(RADIO_LINK_PIPE_NAME, stopping, false);
  if (!pipe.valid()) return failure(error, "could not create the NekoDrop radio-link pipe");
  if (!configure_management_receive(proxy, ReceiveSetup::Sniffer, error) ||
      !proxy.write32(0xce2c, 0x55555555u) || !proxy.clear32(0xcc20, 1) ||
      !update(proxy, 0xc400, (3u << 10) | bit(12) | bit(9) | bit(4), bit(2)) ||
      !proxy.write16(0xc348, (1u << 8) | 1) || !update(proxy, 0x9408, 3, 0) ||
      !proxy.set32(0x9410, 0xfu << 24) || !update(proxy, 0x9414, 0xff00ff, (255u << 16) | 1u) ||
      !proxy.set32(kCmac, kCmacTxRx) || !proxy.clear32(kPcieStop, kManagementStop | kBestEffortStop) ||
      !proxy.set32(kPcieInit, kTxHciEnable)) {
    return failure(error, "could not start the JP NekoDrop radio link");
  }

  struct Command {
    std::uint16_t type;
    std::vector<uint8_t> data;
    std::chrono::steady_clock::time_point queued;
    bool awdl_action = false;
    bool browse = false;
    MacAddress awdl_destination{};
  };
  std::deque<Command> commands;
  std::mutex command_mutex;
  std::atomic_bool client_seen = false;
  std::optional<TxQsel> pending;
  std::chrono::steady_clock::time_point completion_poll_until{};
  uint16_t station_data_sequence = 0;
  const auto submit = [&](std::span<const uint8_t> mpdu, uint8_t mac_id, uint8_t header_size) {
    if (pending || mpdu.size() < std::max<std::size_t>(24, header_size) ||
        mpdu.size() > rings.frame_payload.size) return false;
    const bool management = header_size == 0;
    const auto queue = management ? TxQsel::B0Mgmt : TxQsel::Be0;
    const auto reg = management ? 0x1078u : 0x1058u;
    const auto indices = proxy.read32(reg);
    const auto slot = indices & 0xfff;
    const bool station_nonqos = mac_id == 1 && !management && !(mpdu[0] & 0x80);
    const auto sequence = station_nonqos
        ? static_cast<uint16_t>(station_data_sequence++ & 0xfff)
        : static_cast<uint16_t>((mpdu[22] >> 4) | (uint16_t{mpdu[23]} << 4));
    if (slot >= kInactiveRingEntries || slot != ((indices >> 16) & 0xfff) ||
        !fill_ax_frame_wd({rings.frame_wd.va, rings.frame_wd.size}, rings.frame_payload.pa,
                          mpdu.size(), kWdSequence, mac_id, HwRateV1::Ofdm6, queue, header_size, sequence)) {
      return false;
    }
    const auto &ring = rings.frame_tx[management ? 4 : 0];
    std::ranges::copy(mpdu, rings.frame_payload.va);
    if (station_nonqos) {
      // Both the station and the power-save notification use this sequence
      // space. CCMP authenticates the fragment bits but masks the sequence.
      rings.frame_payload.va[22] = static_cast<uint8_t>((sequence << 4) | (mpdu[22] & 0xf));
      rings.frame_payload.va[23] = static_cast<uint8_t>(sequence >> 4);
    }
    const AxTxBufferDescriptor bd{static_cast<uint16_t>(kAxFrameWdSize), 0x4000,
                                  static_cast<uint32_t>(rings.frame_wd.pa)};
    std::memcpy(ring.va + slot * sizeof(bd), &bd, sizeof(bd));
    std::atomic_thread_fence(std::memory_order_release);
    if (!proxy.write16(reg, static_cast<uint16_t>((slot + 1) % kInactiveRingEntries))) return false;
    pending = queue;
    if (station_config && station_config->channel == channel)
      completion_poll_until = std::chrono::steady_clock::now() + 400us;
    return true;
  };
  std::uint8_t identity_sequence = 0x30;
  MacAddress own{};
  std::optional<AxStation> station_device;
  std::optional<WifiStation> station;
  const bool hopping = station_config && station_config->channel == 9 && (channel == 6 || channel == 44);
  const bool cross_band = hopping && channel == 44;
  uint8_t tuned_channel = hopping ? 9 : channel;
  std::deque<std::vector<uint8_t>> station_rx;
  const auto queue_station_rx = [&](const AxRxPacket &packet) {
    if (!station || tuned_channel != station_config->channel ||
        packet.crc_or_icv_error || station_rx.size() >= 64) return;
    // Runtime MPDU processing enables B_AX_APPEND_FCS. The shared station
    // expects an FCS-free MPDU and CCMP expects the MIC at its very end.
    const auto mpdu = radiotap::strip_fcs(packet.payload, true);
    const RxFrame frame{mpdu.data(), mpdu.size(), -127, tuned_channel, 0, 0};
    if (station->owns(frame)) station_rx.emplace_back(mpdu.begin(), mpdu.end());
  };
  if (station_config) {
    // The station handles CCMP in the host. The hardware security engine
    // must pass the original CCMP header, ciphertext and tag to RX DMA.
    constexpr auto kAxSecurityEngineControl = 0x9d00u;
    constexpr auto kAxHardwareCrypto = 0x3fu;
    if (!proxy.clear32(kAxSecurityEngineControl, kAxHardwareCrypto)) {
      return failure(error, "could not disable hardware crypto for the AX station");
    }
    station_device.emplace(
        [&, role_created = false](const StaParams &params, uint16_t aid, bool valid) mutable {
          using namespace rtw89_regs;
          constexpr auto kMediaReport = H2C_CAT_MAC | (8u << 2);
          constexpr auto kRoleMaintain = kMediaReport | (4u << 8);
          constexpr auto kInfra = mac::NetType::Infrastructure;
          MacAddress client{}, ap{};
          std::ranges::copy(params.addr, client.begin());
          std::ranges::copy(params.bssid, ap.begin());
          const auto cam = mac::build_ax_addr_cam_v0_h2c(client, ap, kInfra, aid, valid);
          const auto join = mac::build_join_info_ax_h2c(1, !valid, kInfra);
          const auto role = mac::build_role_maintain_h2c(1, !valid, kInfra);
          if (valid && !role_created) {
            if (!send_ax_runtime_command(proxy, rings, kRoleMaintain, role, identity_sequence++, error,
                                         queue_station_rx))
              return false;
            role_created = true;
          }
          if ((!valid || aid != 0) &&
              !send_ax_runtime_command(proxy, rings, kMediaReport, join, identity_sequence++, error,
                                       queue_station_rx))
            return false;
          if (!set_ax_cam(proxy, rings, cam, identity_sequence++, error, queue_station_rx)) return false;
          if (valid) return true;
          role_created = false;
          return send_ax_runtime_command(proxy, rings, kRoleMaintain, role, identity_sequence++, error,
                                         queue_station_rx);
        },
        [&](std::span<const uint8_t> mpdu, uint8_t header) { return submit(mpdu, 1, header); });
    station.emplace(*station_device, [](const std::string &line) { std::puts(line.c_str()); });
    if (!station->start(*station_config, error)) return false;
    if (!configure_ax_responses(proxy, mac::NetType::Infrastructure, error)) {
      station->stop();
      return false;
    }
  }
  std::printf("JP channel %u radio-link pipe is ready (20 MHz).\n", static_cast<unsigned>(channel));
  if (service_stop) std::printf("ready on channel %u, waiting for a client\n", static_cast<unsigned>(channel));
  std::thread reader([&] {
    if (!pipe.wait_for_client()) return;
    if (!pipe.send_hello({RADIO_LINK_VERSION, channel, 20, {0, 0}})) return;
    client_seen.store(true);
    if (service_stop) std::puts("client connected");
    while (!stopping()) {
      radio_link_header header{};
      if (!pipe.read_exact(&header, sizeof(header)) || header.length > RADIO_LINK_MAX_PAYLOAD) break;
      Command command{header.type, std::vector<uint8_t>(header.length), {}};
      if (header.length && !pipe.read_exact(command.data.data(), header.length)) break;
      command.queued = std::chrono::steady_clock::now();
      if (station_config && command.type == RADIO_LINK_TX) {
        std::span<const uint8_t> mpdu;
        radiotap::TxParams params;
        if (radiotap::parse_tx_radiotap(command.data, mpdu, params)) {
          command.awdl_action = is_awdl_action(mpdu);
          const auto addresses = wifi_addresses(mpdu);
          if (!hopping && channel == 6 && addresses && addresses->bssid == kAwdlBssid &&
              (addresses->receiver[0] & 1) && !command.awdl_action) {
            constexpr uint8_t ptr[] = {8,'_','a','i','r','d','r','o','p',4,'_','t','c','p',
                                       5,'l','o','c','a','l',0,0,12};
            const auto question = std::ranges::search(mpdu, ptr);
            if (!question.empty()) {
              const auto offset = static_cast<size_t>(question.begin() - mpdu.begin());
              // IPv6 + UDP + DNS header before the first question.
              if (offset >= 60 + 24) {
                const auto ip = mpdu.subspan(offset - 60);
                command.browse = ip[0] >> 4 == 6 && ip[6] == 17 &&
                                 ip[42] == 0x14 && ip[43] == 0xe9 && !(ip[50] & 0x80);
              }
            }
          }
          if (cross_band && addresses && addresses->bssid == kAwdlBssid && !(addresses->receiver[0] & 1u)) {
            command.awdl_destination = addresses->receiver;
          }
        }
      }
      std::lock_guard lock(command_mutex);
      if (hopping) {
        std::erase_if(commands, [&](const Command &old) {
          return old.type == RADIO_LINK_TX && command.queued - old.queued > (old.awdl_action ? 10ms : 1000ms);
        });
      }
      if (commands.size() >= 128) {
        if (hopping && command.type == RADIO_LINK_TX) continue;
        break;
      }
      commands.push_back(std::move(command));
    }
    if (service_stop) std::puts("client gone");
    stop.store(true);
  });

  unsigned forwarded = 0, submitted = 0, released = 0, tx_ok = 0;
  unsigned unicast_rx = 0, matched_rx = 0, unicast_tx = 0, unicast_tx_ok = 0;
  bool pending_awdl = false;
  bool pending_unicast = false;
  std::array<unsigned, 8> unicast_status{};
  auto station_state = WifiStation::State::Idle;
  std::vector<uint8_t> ethernet;
  std::vector<uint8_t> block_ack_reply;
  constexpr std::array<uint8_t, 16> kRouterEntries{0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1};
  // Idle iPhones can offer two 44 windows eight entries apart. Cover the
  // opposite slots in the second half until we learn the phone's timing.
  constexpr std::array<uint8_t, 16> kCrossBandRouterEntries{0, 0, 1, 1, 0, 1, 1, 0, 1, 1, 0, 0, 1, 0, 0, 1};
  const auto &discovery_entries = cross_band ? kCrossBandRouterEntries : kRouterEntries;
  auto cycle_start = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point station_connected_at{};
  uint64_t rx_at_association = 0;
  awdl_sched::PeerSchedule local_sync{};
  awdl_sched::PeerSchedule peer_sync{};
  MacAddress scheduled_peer{};
  unsigned peer_updates = 0;
  const auto monotonic_us = [](std::chrono::steady_clock::time_point time) {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        time.time_since_epoch()).count());
  };
  enum class PowerNotice { None, Sleep, Wake };
  PowerNotice power_pending = PowerNotice::None;
  bool sleep_acked = false, wake_needed = false;
  unsigned wake_retries = 0;
  auto returned_to_ap = cycle_start;
  auto arrived_on_awdl = cycle_start;
  auto last_peer_rx = cycle_start;
  MacAddress active_peer{};
  const auto peer_reply_window = [&](std::chrono::steady_clock::time_point now) {
    // Keep time for the TLS response after a directed frame confirms the
    // handset is on 44. Bound the extra time away from the sleeping AP.
    return cross_band && tuned_channel == channel && active_peer != MacAddress{} &&
           now - last_peer_rx < 40ms && now - arrived_on_awdl < 160ms;
  };
  unsigned channel_switches = 0;
  unsigned prioritized_peer_replies = 0;
  bool announced_this_dwell = false;
  std::chrono::microseconds longest_retune{};
  std::chrono::microseconds total_retune{};
  const auto service_station = [&] {
    if (!station || tuned_channel != station_config->channel || pending || stopping()) return;
    // Firmware commands can consume RX descriptors synchronously. The caller
    // has already returned both receive rings' descriptors before this call.
    const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
    station->tick(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
    for (unsigned count = 0; count < 8 && !pending && !station_rx.empty(); ++count) {
      const auto &frame = station_rx.front();
      station_device->receive(*station, frame);
      station_rx.pop_front();
    }
    if (!pending && (!block_ack_reply.empty() || station->take_addba(block_ack_reply))) {
      if (station_device->sta_transmit(block_ack_reply.data(), block_ack_reply.size(), TxRate{}, false) == 0) {
        block_ack_reply.clear();
      }
    }
    if (!pending && station->state() == WifiStation::State::Running &&
        station->tap().read(ethernet, 0) && !ethernet.empty()) {
      station->on_ethernet(ethernet.data(), ethernet.size());
    }
    if (station->state() != station_state) {
      station_state = station->state();
      if (station_state == WifiStation::State::Running) {
        station_connected_at = std::chrono::steady_clock::now();
        rx_at_association = station->rx_packets();
      }
      std::printf("event: wifi %s\n", station->state_name());
    }
    if (!error.empty()) stop.store(true);
  };
  bool station_first = true;
  auto next_station_report = std::chrono::steady_clock::now() + 5s;
  unsigned station_acked = 0, station_failed = 0;
  auto last_action = std::chrono::steady_clock::time_point{};
  unsigned aligned_queries = 0, late_queries = 0;
  struct DiscoveryStats {
    unsigned queries = 0, answers = 0, tcp_syn = 0;
    void observe(std::span<const uint8_t> frame) {
      // AWDL SNAP and aggregation headers vary. Locate the IPv6 EtherType
      // within the first subframe and count only discovery metadata.
      for (size_t i = 24; i <= 76 && i + 62 <= frame.size(); ++i) {
        if (frame[i] != 0x86 || frame[i+1] != 0xdd || frame[i+2] >> 4 != 6) continue;
        const auto ip = frame.subspan(i + 2);
        if (ip[6] == 17 && ip[42] == 0x14 && ip[43] == 0xe9) {
          if (ip[50] & 0x80) ++answers;
          else ++queries;
        }
        if (ip[6] == 6 && (ip[53] & 2)) ++tcp_syn;
        return;
      }
    }
  } discovery_tx, discovery_rx;
  std::vector<uint8_t> wire;
  while (!stopping() && !proxy.failed()) {
    for (std::size_t rx_queue = 0; rx_queue < rings.rx_buffers.size(); ++rx_queue) {
      const auto reg = rx_queue == 0 ? kRxqIndex : kRpqIndex;
      auto indices = proxy.read32(reg);
      auto host = indices & 0xfff;
      const auto producer = (indices >> 16) & 0xfff;
      if (host >= kRtl8851beRxEntries || producer >= kRtl8851beRxEntries) {
        stop.store(true);
        break;
      }
      std::atomic_thread_fence(std::memory_order_acquire);
      while (host != producer) {
        const auto &buffer = rings.rx_buffers[rx_queue][host];
        const std::span bytes{buffer.va, buffer.size};
        const auto packet = parse_ax_rx_packet(bytes);
        if (packet && pending && packet->type == RxPktType::TxRelHost) {
          for (std::size_t offset = 0; offset + 4 <= packet->payload.size(); offset += 4) {
            const auto report = parse_ax_tx_release(packet->payload.subspan(offset, 4));
            if (report && report->sequence == kWdSequence && report->queue == *pending) {
              if (power_pending == PowerNotice::Sleep) {
                sleep_acked = report->status == 0;
              } else if (power_pending == PowerNotice::Wake) {
                wake_needed = report->status != 0;
                if (wake_needed) ++wake_retries;
              }
              power_pending = PowerNotice::None;
              if (pending_awdl) {
                ++released;
                tx_ok += report->status == 0;
                if (pending_unicast) {
                  unicast_tx_ok += report->status == 0;
                  ++unicast_status[report->status];
                }
              }
              if (!pending_awdl && station) {
                if (report->status == 0) ++station_acked;
                else ++station_failed;
              }
              pending_awdl = false;
              pending.reset();
              break;
            }
          }
        }
        if (rx_queue == 0 && packet && packet->type == RxPktType::Wifi) queue_station_rx(*packet);
        if (rx_queue == 0 && packet && packet->type == RxPktType::Wifi &&
            tuned_channel == channel && pipe.connected()) {
          const auto mpdu = radiotap::strip_fcs(packet->payload, true);
          const auto addresses = wifi_addresses(mpdu);
          const bool action = is_awdl_action(mpdu);
          if (action && addresses && addresses->source != own && !packet->crc_or_icv_error)
            last_action = std::chrono::steady_clock::now();
          if (station && !action && !packet->crc_or_icv_error && addresses &&
              addresses->bssid == kAwdlBssid && (addresses->receiver == own || (addresses->receiver[0] & 1)))
            discovery_rx.observe(mpdu);
          if (hopping && action && addresses && !packet->crc_or_icv_error && addresses->source != own) {
            const auto now_us = monotonic_us(std::chrono::steady_clock::now());
            awdl_sched::PeerSyncInfo info{};
            if ((scheduled_peer == addresses->source || !ax_peer_schedule_usable(peer_sync, now_us)) &&
                awdl_sched::peerSyncFromAction(mpdu.data(), mpdu.size(), &info) &&
                std::ranges::find(info.channels, channel) != std::end(info.channels)) {
              if (scheduled_peer != addresses->source || !ax_peer_schedule_usable(peer_sync, now_us)) {
                peer_sync = {};
                scheduled_peer = addresses->source;
              }
              // Keep the last longer-lived anchor through epochs where our
              // handset announces only a single channel-6 slot.
              if (peer_sync.valid && !peer_sync.fresh(now_us)) peer_sync.invalidate();
              peer_sync.note(info, now_us, channel);
              ++peer_updates;
            }
          }
          if (!packet->crc_or_icv_error && addresses && own != MacAddress{} &&
              addresses->receiver == own && (mpdu[0] & 0x0c) == 0x08) {
            ++unicast_rx;
            matched_rx += packet->addr1_match;
            if (cross_band && packet->addr1_match && addresses->bssid == kAwdlBssid) {
              active_peer = addresses->source;
              last_peer_rx = std::chrono::steady_clock::now();
            }
          }
          if ((action || (addresses && addresses->bssid == kAwdlBssid)) &&
              radiotap::append_ax_rx_wire(bytes, true, channel, wire)) ++forwarded;
        }
        host = (host + 1) % kRtl8851beRxEntries;
      }
      proxy.write16(reg, static_cast<std::uint16_t>(host));
    }
    if (!wire.empty()) {
      if (!pipe.send_raw(wire)) stop.store(true);
      wire.clear();
    }
    if (hopping && !pending && !stopping()) {
      const auto now = std::chrono::steady_clock::now();
      const auto now_us = monotonic_us(now);
      const auto association_guard = cross_band ? 600ms : 2000ms;
      const bool running = station->can_leave_channel(now_us) && own != MacAddress{} &&
                           now - station_connected_at >= association_guard && station->rx_packets() > rx_at_association;
      // Allow two consecutive extended windows for discovery and TLS.
      // Use the outgoing daemon sync counter once it has an anchor.
      const bool discovery_window = local_sync.fresh(now_us)
          ? !discovery_entries[local_sync.eawAt(now_us, nullptr) % discovery_entries.size()]
          : (now - cycle_start) % 256ms < 128ms;
      const bool window = ax_peer_schedule_usable(peer_sync, now_us)
          ? ax_peer_window(peer_sync, now_us, false, cross_band ? kAxCrossBandRetuneLeadUs : kAxRetuneLeadUs)
          : discovery_window;
      const bool want_awdl = running && (window || peer_reply_window(now)) &&
                             !wake_needed && now - returned_to_ap >= 24ms;
      // A busy LAN can keep the RX queue nonempty indefinitely. Give it a
      // bounded share on channel 9, then allow the peer's AWDL window.
      if (tuned_channel == 9 && want_awdl && !sleep_acked) {
        if (station_device->notify_power_save(true)) power_pending = PowerNotice::Sleep;
      } else if ((tuned_channel == 9 && want_awdl && sleep_acked) ||
                 (tuned_channel == channel && !want_awdl)) {
        const auto &destination = want_awdl ? (cross_band ? kAwdl5G : kPassive2G) : kStation9;
        const auto retune_started = std::chrono::steady_clock::now();
        const bool retuned = cross_band
            ? proxy.clear32(kCmac, kCmacTxRx) && switch_band && switch_band(destination) &&
              proxy.set32(kCmac, kCmacTxRx)
            : retune_ax_2g(proxy, destination, error);
        if (!retuned) {
          if (error.empty()) error = "AX channel switch failed before frame I/O could resume";
          break;
        }
        const auto retune_finished = std::chrono::steady_clock::now();
        const auto delay = std::chrono::duration_cast<std::chrono::microseconds>(retune_finished - retune_started);
        longest_retune = std::max(longest_retune, delay);
        total_retune += delay;
        tuned_channel = static_cast<uint8_t>(destination.number);
        announced_this_dwell = false;
        active_peer = {};
        if (want_awdl) arrived_on_awdl = retune_finished;
        ++channel_switches;
        wake_needed = !want_awdl;
        if (wake_needed) returned_to_ap = retune_finished;
        sleep_acked = false;
      } else if (tuned_channel == 9 && sleep_acked) {
        // An ACK arrived just as the window closed; stay home and wake the AP.
        wake_needed = true;
        sleep_acked = false;
      }
      if (wake_needed && !pending && station_device->notify_power_save(false))
        power_pending = PowerNotice::Wake;
    }
    const bool tx_idle = !pending;
    if (station_first) service_station();
    if (!pending && !stopping()) {
      std::optional<Command> command;
      {
        std::lock_guard lock(command_mutex);
        const auto now = std::chrono::steady_clock::now();
        if (hopping) {
          std::erase_if(commands, [&](const Command &old) { return old.awdl_action && now - old.queued > 10ms; });
        }
        const auto now_us = monotonic_us(now);
        const bool can_send = tuned_channel == channel &&
            (!hopping || !ax_peer_schedule_usable(peer_sync, now_us) || ax_peer_window(peer_sync, now_us, true));
        if (peer_reply_window(now)) {
          const auto reply = std::ranges::find(commands, active_peer, &Command::awdl_destination);
          if (reply != commands.end()) {
            command = std::move(*reply);
            commands.erase(reply);
            ++prioritized_peer_replies;
          }
        }
        if (!command && cross_band && can_send && own != MacAddress{} && !announced_this_dwell) {
          const auto announcement = std::ranges::find(commands, true, &Command::awdl_action);
          if (announcement != commands.end()) {
            command = std::move(*announcement);
            commands.erase(announcement);
          }
        }
        if (!command && !commands.empty() &&
            (can_send || (commands.front().type != RADIO_LINK_TX && own == MacAddress{}))) {
          // The daemon schedules multicast in slots 0 and 10. A phone
          // visiting channel 6 can miss both. Keep only browse traffic
          // waiting for a recent action, never delaying data or control.
          const bool present = now - last_action < 12ms;
          const auto ready = std::ranges::find_if(commands, [&](const Command &c) {
            return !c.browse || present || now - c.queued >= 240ms;
          });
          if (ready != commands.end()) {
            if (ready->browse) {
              if (present) ++aligned_queries;
              else ++late_queries;
            }
            command = std::move(*ready);
            commands.erase(ready);
          }
        }
        // While waiting for the station or the peer's slot, keep control
        // commands from getting stuck behind the daemon's discovery traffic.
        if (!command && hopping && own == MacAddress{}) {
          const auto control = std::ranges::find_if(commands, [](const Command &c) {
            return c.type == RADIO_LINK_SET_ADDRESS;
          });
          if (control != commands.end()) {
            command = std::move(*control);
            commands.erase(control);
          }
        }
      }
      if (command && command->type == RADIO_LINK_SET_ADDRESS && command->data.size() == own.size() &&
          !(command->data[0] & 1)) {
        MacAddress requested{};
        std::ranges::copy(command->data, requested.begin());
        if (requested != MacAddress{} && requested != own) {
          if (station_device && std::ranges::equal(requested, station_device->sta_params().addr)) {
            error = "RTL8851BE station and AWDL require separate MAC addresses";
            stop.store(true);
          } else if (!set_ax_awdl_identity(proxy, rings, requested, identity_sequence++, error,
                                           station ? mac::NetType::Infrastructure : mac::NetType::AdHoc,
                                           queue_station_rx)) {
            stop.store(true);
          } else {
            own = requested;
            std::puts("AX AWDL station identity acknowledged by firmware.");
          }
        }
      }
      if (command && command->type == RADIO_LINK_TX && tuned_channel == channel && own != MacAddress{}) {
        std::span<const uint8_t> mpdu;
        radiotap::TxParams params;
        if (radiotap::parse_tx_radiotap(command->data, mpdu, params) &&
            mpdu.size() >= 24 && mpdu.size() <= rings.frame_payload.size) {
          const auto addresses = wifi_addresses(mpdu);
          const bool management = is_awdl_action(mpdu);
          std::vector<uint8_t> advertised;
          if (hopping && management) {
            // The down counter describes when the daemon made the frame.
            // Never put a sync frame queued through an entire slot on air.
            const auto now = std::chrono::steady_clock::now();
            if (now - command->queued > 10ms) continue;
            const auto now_us = monotonic_us(now);
            auto router_entries = discovery_entries;
            awdl_sched::PeerSyncInfo sync{};
            if (awdl_sched::peerSyncFromAction(mpdu.data(), mpdu.size(), &sync)) {
              local_sync.note(sync, monotonic_us(command->queued), channel);
            }
            if (local_sync.fresh(now_us) && ax_peer_schedule_usable(peer_sync, now_us))
              router_entries = ax_router_entries(peer_sync, peer_sync.eawAt(now_us, nullptr),
                                                 local_sync.eawAt(now_us, nullptr));
            advertised.assign(mpdu.begin(), mpdu.end());
            if (awdl_plan::rewrite_frame(advertised.data(), advertised.size(), router_entries.data(), 9))
              mpdu = advertised;
          }
          const bool data = (mpdu[0] & 0x0c) == 0x08 && (mpdu[1] & 3) == 0;
          const auto header_size = static_cast<uint8_t>(data ? (mpdu[0] & 0x80 ? 26 : 24) : 0);
          if (addresses && addresses->source == own &&
              (management || (data && addresses->bssid == kAwdlBssid)) && submit(mpdu, 0, header_size)) {
            ++submitted;
            if (station && data) discovery_tx.observe(mpdu);
            announced_this_dwell |= management;
            pending_awdl = true;
            pending_unicast = data && (addresses->receiver[0] & 1u) == 0;
            unicast_tx += pending_unicast;
          }
        }
      }
    }
    if (!station_first) service_station();
    if (station && std::chrono::steady_clock::now() >= next_station_report) {
      next_station_report = std::chrono::steady_clock::now() + 5s;
      station_device->log_receive_counts();
      std::printf("AX discovery browse aligned=%u fallback=%u\n", aligned_queries, late_queries);
      std::printf("AX discovery tx/rx: queries=%u/%u answers=%u/%u syn=%u/%u\n",
                  discovery_tx.queries, discovery_rx.queries, discovery_tx.answers,
                  discovery_rx.answers, discovery_tx.tcp_syn, discovery_rx.tcp_syn);
      const auto &rx = station->rx_stats();
      std::printf("AX station TAP packets: rx=%llu tx=%llu unicast_rx=%llu unicast_tx=%llu "
                  "acked=%u failed=%u tap_failed=%llu not_llc=%llu pending=%d\n",
                  station->rx_packets(), station->tx_packets(), station->rx_unicast(), station->tx_unicast(),
                  station_acked, station_failed, rx.tap_failed, rx.not_llc, int(pending.has_value()));
    }
    if (tx_idle && station) station_first = !station_first;
    // RX and TAP share a single outstanding TX with AWDL. Check short
    // completions promptly, but back off if firmware is retrying a frame.
    if (pending && std::chrono::steady_clock::now() < completion_poll_until)
      std::this_thread::yield();
    else
      std::this_thread::sleep_for(200us);
  }
  stop.store(true);
  reader.join();
  if (station) {
    if (hopping) std::printf("AX channel 9/%u switches: %u, peer sync updates: %u, AP wake retries: %u, mean retune: %lld us, longest retune: %lld us.\n",
                             static_cast<unsigned>(channel), channel_switches, peer_updates, wake_retries,
                             static_cast<long long>(channel_switches ? total_retune.count() / channel_switches : 0),
                             static_cast<long long>(longest_retune.count()));
    if (cross_band) std::printf("AX replies prioritized after directed receive: %u.\n", prioritized_peer_replies);
    station_device->log_receive_counts();
    std::printf("AX station TAP packets: RX=%llu TX=%llu.\n",
                static_cast<unsigned long long>(station->rx_packets()),
                static_cast<unsigned long long>(station->tx_packets()));
    station->stop();
  }
  std::printf("JP radio link: client=%u, forwarded=%u, submitted=%u, released=%u, TX OK=%u.\n",
              static_cast<unsigned>(client_seen.load()), forwarded, submitted, released, tx_ok);
  std::printf("AWDL unicast data: RX=%u CAM matches=%u, TX=%u TX OK=%u retry limit=%u lifetime=%u MAC ID drop=%u.\n",
              unicast_rx, matched_rx, unicast_tx, unicast_tx_ok, unicast_status[1], unicast_status[2], unicast_status[3]);
  // The caller closes CMAC before restoring the coexistence grant.
  const bool tx_stopped = proxy.set32(kPcieStop, kManagementStop | kBestEffortStop) &&
                          proxy.clear32(kPcieInit, kTxHciEnable);
  if (!tx_stopped || proxy.failed()) return failure(error, "JP radio-link PCIe cleanup failed");
  if (!error.empty()) return false;
  return client_seen.load() || (service_stop && service_stop->load()) ||
         failure(error, "the JP radio link received no NekoDrop client connection");
}

bool send_wcpu_packet(RegProxy &proxy, const DmaBuf &ring, const DmaBuf &buffer,
                      std::uint16_t &slot, std::span<const std::uint8_t> payload, bool download) {
  const auto total = kAxFwTxDescSize + payload.size();
  const auto available = std::span(buffer.va, buffer.size);
  if (total > available.size() || !fill_txdesc_fwcmd_ax(payload.size(), download, available)) return false;
  std::copy(payload.begin(), payload.end(), available.begin() + kAxFwTxDescSize);
  // AX TXBD is length, last-segment flag, and a 32-bit physical address.
  const AxTxBufferDescriptor descriptor{static_cast<std::uint16_t>(total), 0x4000,
                                        static_cast<std::uint32_t>(buffer.pa)};
  std::memcpy(ring.va + slot * sizeof(descriptor), &descriptor, sizeof(descriptor));
  std::atomic_thread_fence(std::memory_order_release);
  slot = static_cast<std::uint16_t>((slot + 1u) % kRingEntries);
  std::uint32_t status = 0;
  // One outstanding packet keeps this diagnostic ring bounded and makes the
  // same DMA payload buffer reusable only after hardware advances its index.
  return proxy.write16(kChannel12Index, slot) &&
         poll(proxy, kChannel12Index, 0x0fff0000, std::uint32_t{slot} << 16,
              std::chrono::milliseconds(100), status);
}

bool wait_ax_command_ack(RegProxy &proxy, const AxFirmwareRings &rings, std::uint32_t command,
                         std::uint8_t sequence, std::string &error, const AxWifiRx &on_wifi_rx = {}) {
  using namespace std::chrono_literals;
  using namespace rtw89_regs;
  constexpr uint32_t kDoneAck = H2C_CAT_MAC | (1u << 8);
  constexpr uint32_t kCommandMask = H2C_HDR_CAT | H2C_HDR_CLASS | H2C_HDR_FUNC;
  const auto host_slot = proxy.read16(kRxqIndex) & 0xfff;
  if (proxy.failed() || host_slot >= kRtl8851beRxEntries) return failure(error, "RXQ host index read failed");
  auto slot = static_cast<uint16_t>(host_slot);
  unsigned received = 0;
  const auto deadline = std::chrono::steady_clock::now() + 400ms;
  do {
    const auto index = proxy.read32(kRxqIndex);
    const auto hardware_slot = (index >> 16) & 0xfff;
    if (proxy.failed() || hardware_slot >= kRtl8851beRxEntries) {
      return failure(error, "firmware initialized, but RXQ index read failed");
    }
    if (slot == hardware_slot) {
      std::this_thread::sleep_for(1ms);
      continue;
    }
    std::atomic_thread_fence(std::memory_order_acquire);
    const auto frame = parse_ax_rx_packet({rings.rx_buffers[0][slot].va, kRxBufferSize});
    if (on_wifi_rx && frame && frame->type == RxPktType::Wifi) on_wifi_rx(*frame);
    const auto packet = frame && frame->type == RxPktType::C2h ? frame->payload : std::span<const uint8_t>{};
    ++received;
    const bool done = packet.size() >= 12 &&
        (read_le32(packet.data()) & kCommandMask) == kDoneAck;
    const auto ack = done ? read_le32(packet.data() + 8) : 0;
    slot = static_cast<uint16_t>((slot + 1) % kRtl8851beRxEntries);
    if (!proxy.write16(kRxqIndex, slot)) return failure(error, "RXQ descriptor return failed");
    if (done && (ack & kCommandMask) == command && (ack >> 24) == sequence) {
      return (ack & RTW89_C2H_DONE_ACK_W2_H2C_RETURN) == 0 || failure(error, "firmware rejected the H2C command");
    }
  } while (std::chrono::steady_clock::now() < deadline);
  error = "RTL8851BE C2H Done ACK timed out (RXQ completions: " +
          std::to_string(received) + ")";
  return false;
}

bool verify_wcpu_command(RegProxy &proxy, const AxFirmwareRings &rings, std::uint16_t &tx_slot,
                         std::uint8_t sequence, std::string &error) {
  using namespace rtw89_regs;
  constexpr uint32_t kCommand = H2C_CAT_MAC | (H2C_CL_FW_INFO << 2) | (H2C_FUNC_LOG_CFG << 8);
  const std::array<uint32_t, 5> command{kCommand | (std::uint32_t{sequence} << 24), 20 | H2C_HDR_DONE_ACK, 0x204, 0, 0};
  if (!proxy.clear32(kPcieStop, kStopRxq) || !proxy.set32(kPcieInit, kRxHciEnable) ||
      !send_wcpu_packet(proxy, rings.command, rings.payload, tx_slot,
                        std::span(reinterpret_cast<const uint8_t *>(command.data()), sizeof(command)), false))
    return failure(error, "log-config H2C was not submitted");
  return wait_ax_command_ack(proxy, rings, kCommand, sequence, error);
}

bool send_ax_runtime_command(RegProxy &proxy, const AxFirmwareRings &rings, uint32_t command,
                             std::span<const uint8_t> payload, uint8_t sequence, std::string &error,
                             const AxWifiRx &on_wifi_rx) {
  using namespace rtw89_regs;
  constexpr std::size_t kHeaderSize = 8;
  std::array<uint8_t, kHeaderSize + 60> packet{};
  if (payload.size() > packet.size() - kHeaderSize) return failure(error, "AX runtime command is too large");
  const auto size = static_cast<uint32_t>(kHeaderSize + payload.size());
  const std::array<uint32_t, 2> header{
      command | (uint32_t{sequence} << 24), size | H2C_HDR_DONE_ACK};
  std::memcpy(packet.data(), header.data(), kHeaderSize);
  std::ranges::copy(payload, packet.begin() + kHeaderSize);
  auto slot = static_cast<uint16_t>(proxy.read16(kChannel12Index) & 0xfff);
  if (proxy.failed() || slot >= kRingEntries || !proxy.clear32(kPcieStop, kStopChannel12))
    return failure(error, "could not open CH12 for the AX runtime command");
  const bool submitted = send_wcpu_packet(proxy, rings.command, rings.payload, slot,
                                          std::span(packet).first(size), false);
  const bool stopped = proxy.set32(kPcieStop, kStopChannel12);
  if (!submitted || !stopped) return failure(error, "could not submit the AX runtime command");
  return wait_ax_command_ack(proxy, rings, command, sequence, error, on_wifi_rx);
}

bool set_ax_cam(RegProxy &proxy, const AxFirmwareRings &rings, const std::array<uint8_t, 60> &cam,
                std::uint8_t sequence, std::string &error, const AxWifiRx &on_wifi_rx) {
  constexpr auto kCommand = rtw89_regs::H2C_CAT_MAC | (6u << 2);
  return send_ax_runtime_command(proxy, rings, kCommand, cam, sequence, error, on_wifi_rx);
}

bool configure_ax_responses(RegProxy &proxy, mac::NetType mode, std::string &error) {
  // Align with the RTL8852BE station receive and response setup. Bluetooth
  // arbitration still controls the separate RF grant; keep Wi-Fi CCA on.
  if (!update(proxy, 0xc400, 3u << 10, static_cast<uint32_t>(mode) << 10) ||
      !update(proxy, 0xce20, bit(0) | bit(4) | bit(5), bit(1)) ||
      !proxy.clear32(0xc390, bit(21)) || !proxy.clear32(0xcc04, bit(25)) ||
      !update(proxy, 0xc090, 0xfu << 8, 3u << 8)) {
    return failure(error, "could not configure automatic station responses");
  }
  return true;
}

bool set_ax_awdl_identity(RegProxy &proxy, const AxFirmwareRings &rings, const MacAddress &address,
                         std::uint8_t sequence, std::string &error, mac::NetType receive_mode,
                         const AxWifiRx &on_wifi_rx) {
  const auto cam = mac::build_ax_addr_cam_v0_h2c(address, kAwdlBssid, mac::NetType::AdHoc, 0, true);
  return set_ax_cam(proxy, rings, cam, sequence, error, on_wifi_rx) &&
         configure_ax_responses(proxy, receive_mode, error);
}

bool upload_rf_register_pages(RegProxy &proxy, const AxFirmwareRings &rings, std::uint16_t &slot,
                              std::span<const ElmRegister> table, std::string &error) {
  // Linux rtw89_phy_config_rf_reg_fw() mirrors the path A register sequence
  // to the WCPU. Open only the firmware TX channel, leaving RX DMA running.
  constexpr std::uint32_t kPageWords = 500, kMaxPages = 3;
  constexpr std::uint32_t kOutsrcRfA = 2u | (8u << 2);
  constexpr std::size_t kHeaderWords = 2;
  std::vector<std::uint32_t> words;
  words.reserve(table.size());
  for (const auto &[address, value] : table) {
    if (address < 0xf9 || address > 0xfe) words.push_back((address << 20) | value);
  }
  if (words.empty() || words.size() > kPageWords * kMaxPages)
    return failure(error, "RF register table cannot be represented as WCPU pages");
  if (!proxy.clear32(kPcieStop, kStopPcieIo | kStopChannel12) || !proxy.set32(kPcieInit, kTxHciEnable))
    return failure(error, "could not reopen CH12 for the WCPU radio register table");

  const auto total_pages = static_cast<std::uint32_t>((words.size() + kPageWords - 1) / kPageWords);
  std::array<std::uint32_t, kPageWords + kHeaderWords> packet{};
  bool sent = true;
  for (std::uint32_t page = 0; page < total_pages && sent; ++page) {
    const auto first = page * kPageWords;
    const auto count = (std::min)(words.size() - first, std::size_t{kPageWords});
    const auto bytes = (count + kHeaderWords) * sizeof(packet[0]);
    packet[0] = kOutsrcRfA | (page << 8) | ((page + 3u) << 24);
    packet[1] = static_cast<std::uint32_t>(bytes);
    std::copy_n(words.begin() + first, count, packet.begin() + kHeaderWords);
    sent = send_wcpu_packet(proxy, rings.command, rings.payload, slot,
                            {reinterpret_cast<const std::uint8_t *>(packet.data()), bytes}, false);
  }
  const bool acknowledged = sent && verify_wcpu_command(proxy, rings, slot, 6, error);
  const bool stopped = proxy.set32(kPcieStop, kStopChannel12) && proxy.clear32(kPcieInit, kTxHciEnable);
  if (!stopped) return failure(error, "CH12 DMA did not stop after WCPU radio register upload");
  if (!sent) return failure(error, "CH12 did not accept a WCPU radio register page");
  if (!acknowledged) return false;
  std::printf("Uploaded %u RF register pages to WCPU; subsequent CH12 command acknowledged.\n", total_pages);
  return true;
}

bool transfer_wcpu_image(RegProxy &proxy, const AxFirmwareRings &rings,
                         const FirmwareImage &image, const Rtl8851beCalibration &calibration,
                         std::span<const ElmRegister> radio, std::span<const ElmRegister> gain,
                         std::string &error, Rtl8851beRun run, const std::atomic_bool *service_stop,
                         const StaConfig *station_config) {
  using namespace std::chrono_literals;
  std::uint32_t status = 0;
  // 8851B PCIe timing and channel partition from rtw89_pci_mode_op() and
  // rtw89_bd_ram_table_single. Other channels have valid empty rings so BDRAM
  // can initialize every partition. Their PCIe gates remain stopped.
  if (!proxy.clear32(0x1008, bit(5)) || !proxy.clear32(kSysPower, bit(14)) ||
      !update(proxy, kSysSdio, bit(15) | bit(14), bit(15)) ||
      !update_gen1_mdio(proxy, 0x1b, 0xf000, 0x1000) || // DPHY CMU enable delay
      !update_gen1_mdio(proxy, 0x1d, 0x000c, 0x000c) || // AUTOK averaging count
      !proxy.set32(kHciOption, kWakePcie) || !update(proxy, 0x11d8, 0xf3, 0x83) ||
      !proxy.set32(0x1014, 0x70f) ||
      !proxy.set32(0x1018, 3) ||
      !update(proxy, kPcieInit, bit(18) | bit(12) | (7u << 14) | (7u << 8),
              (7u << 8) | (3u << 14) | bit(12)) ||
      !update(proxy, 0x13f0, 0x70010, 0x70000) || !update(proxy, 0x1004, 0x0f0f0000, 0x01010000) ||
      !proxy.set32(0x8810, 1) || !proxy.clear32(0x9a00, 2)) {
    return failure(error, "PCIe AX timing and descriptor configuration failed");
  }
  struct Region { std::uint32_t count_reg, base_reg, bdram_reg, assignment; };
  constexpr std::array<Region, 6> kDisabledRegions{{
      {0x1024, 0x1110, 0x1200, 0x020500}, {0x1026, 0x1118, 0x1204, 0x020505},
      {0x1028, 0x1120, 0x1208, 0x02050a}, {0x102a, 0x1128, 0x120c, 0x02050f},
      {0x1034, 0x1150, 0x1220, 0x010414}, {0x1036, 0x1158, 0x1224, 0x010418}}};
  const auto program_ring = [&](std::uint32_t count, std::uint32_t base, const DmaBuf &buffer, std::uint16_t entries) {
    return proxy.write16(count, entries) && proxy.write32(base, static_cast<std::uint32_t>(buffer.pa)) &&
           proxy.write32(base + 4, 0);
  };
  for (std::size_t i = 0; i < kDisabledRegions.size(); ++i) {
    const auto &region = kDisabledRegions[i];
    if (!program_ring(region.count_reg, region.base_reg, rings.frame_tx[i], kInactiveRingEntries) ||
        !proxy.write32(region.bdram_reg, region.assignment)) {
      return failure(error, "could not partition BDRAM for disabled TX channels");
    }
  }
  if (!program_ring(0x1020, 0x1100, rings.rx[0], kRtl8851beRxEntries) ||
      !program_ring(0x1022, 0x1108, rings.rx[1], kRtl8851beRxEntries) ||
      !program_ring(kChannel12Count, kChannel12BaseLow, rings.command, kRingEntries) ||
      !proxy.write32(kChannel12Ram, 0x01041c)) return failure(error, "channel 12 or inactive RX ring setup failed");
  // rtw89_mac_ctrl_hci_dma_trx(true) also opens these internal MAC gates.
  // Keeping PCIe stopped still prevents bus-master transfers during reset.
  if (!proxy.set32(kMacHciFunc, 3)) return failure(error, "internal MAC HCI gates could not be enabled");
  if (!proxy.set32(kPcieInit, bit(3)) || !poll(proxy, kPcieInit, bit(3), 0, 30ms, status)) {
    std::ostringstream detail;
    detail << "RTL8851BE BDRAM reset did not clear: INIT_CFG1=0x" << std::hex << status
           << " DMA_STOP=0x" << proxy.read32(kPcieStop) << " DMA_BUSY=0x" << proxy.read32(kPcieBusy)
           << " DMAC_CLK=0x" << proxy.read32(kDmacClock) << " HCI_FUNC=0x" << proxy.read32(kMacHciFunc);
    error = detail.str();
    return false;
  }
  if (!proxy.clear32(kPcieStop, kStopPcieIo | kStopChannel12) || !proxy.set32(kPcieInit, kTxHciEnable))
    return failure(error, "channel 12 DMA could not be enabled");
  if (!release_download_rom(proxy, error)) return false;
  std::vector<std::uint8_t> header;
  if (build_fwdl_h2c_header(image, 0, header, &error) != FirmwareError::None) return false;
  std::uint16_t slot = 0;
  if (!send_wcpu_packet(proxy, rings.command, rings.payload, slot, header, false) ||
      !poll(proxy, kWcpuControl, kWcpuDownloadReady, kWcpuDownloadReady, 400ms, status) ||
      !proxy.write32(0x0160, 0) || !proxy.write32(0x0164, 0)) {
    return failure(error, "ROM did not accept the firmware header on channel 12");
  }
  const auto deadline = std::chrono::steady_clock::now() + 6s;
  for (const auto &chunk : image.chunks) {
    if (std::chrono::steady_clock::now() >= deadline ||
        !send_wcpu_packet(proxy, rings.command, rings.payload, slot, image.bytes_at(chunk.payload_offset, chunk.size), true)) {
      return failure(error, "channel 12 stopped consuming firmware data");
    }
  }
  if (!poll(proxy, kWcpuControl, kWcpuStatus, 7u << 5, 400ms, status)) {
    error = "RTL8851BE firmware did not reach WCPU init ready, status " + std::to_string((status & kWcpuStatus) >> 5);
    return false;
  }
  const auto baseband = phy_table(image, 2); // RTW89_FW_ELEMENT_ID_BB_REG
  const auto nctl = phy_table(image, 8); // RTW89_FW_ELEMENT_ID_RF_NCTL
  // The RTL8852BE enables the PHY clocks immediately after FWDL, then
  // initializes runtime DMAC and CMAC, then resets the PHY before its tables.
  if (!nctl.empty()) {
    if (!proxy.clear32(kCmac, kCmacTxRx)) return failure(error, "could not close CMAC gates after FWDL");
    if (!enable_bb_rf(proxy, error)) return false;
    std::puts("Enabled PHY clocks after FWDL and before runtime MAC initialization.");
  }
  if (!verify_wcpu_command(proxy, rings, slot, 1, error) ||
      !initialize_runtime_dmac(proxy, error)) return false;
  if (!proxy.clear32(kPcieStop, kStopPcieIo | kStopChannel12) || !proxy.set32(kPcieInit, kTxHciEnable))
    return failure(error, "SCC channel 12 could not be reopened after DMAC setup");
  if (!verify_wcpu_command(proxy, rings, slot, 2, error)) {
    error = "SCC runtime DMAC: " + error;
    return false;
  }
  if (!check_cmac_and_baseband(proxy, error)) return false;
  // Legacy firmware lacks the register elements and still supports the earlier diagnostics.
  if (nctl.empty()) return baseband.empty() || load_ax_phy_table(proxy, baseband, 0x4020, error);
  if (baseband.empty() || radio.empty()) return failure(error, "RF setup requires BB and radio register tables");
  return probe_rf_controller(proxy, rings, slot, baseband, nctl, radio, gain, calibration, rings.rx_buffers[0],
                             error, run, service_stop, station_config);
}

} // namespace

bool rtl8851be_power_on(RegProxy &proxy, std::uint8_t &cut, std::string &error) {
  if (!expected_board(proxy)) return failure(error, "power-on requires the E100105B register proxy");
  const auto config = proxy.read32(kSysConfig);
  if (proxy.failed() || config == 0xffffffffu || config == 0xeaeaeaeau) {
    return failure(error, "could not read the chip cut");
  }
  cut = static_cast<std::uint8_t>((config >> 12) & 0xf);

  std::uint32_t status = 0;
  using namespace std::chrono_literals;
  if (!proxy.clear32(kSysPower, bit(12) | bit(11)) || !proxy.set32(kSysPower, bit(18)) ||
      !proxy.set32(kLowPower, bit(1)) || !proxy.clear32(kSysPower, bit(15)) ||
      !proxy.clear32(kSysPower, bit(10)) ||
      !poll(proxy, kSysPower, kSystemPowerReady, kSystemPowerReady, 20ms, status) ||
      !proxy.set32(kSysPower, kWlanOn) || !proxy.set32(kSysPower, kMacPowerOn) ||
      !poll(proxy, kSysPower, kMacPowerOn, 0, 20ms, status)) {
    return failure(error, "MAC power-on acknowledgement failed");
  }
  if (!proxy.set8(kPlatform, 1) || !proxy.clear8(kPlatform, 1) || !proxy.set8(kPlatform, 1) ||
      !proxy.clear8(kPlatform, 1) || !proxy.set8(kPlatform, 1) ||
      !proxy.clear32(kSysSdio, bit(12)) ||
      !program_xtal(proxy, {{0x90, 0x04, 0x04}, {0x90, 0x08, 0x08}, {0x90, 0x10, 0},
                            {0x90, 0x01, 0x01}, {0x90, 0x02, 0x02}, {0x90, 0x80, 0},
                            {0xa1, 0x02, 0}, {0x24, 0x70, 0}, {0x26, 0x0f, 0}, {0x15, 0x10, 0}})) {
    return failure(error, "platform or XTAL initialization failed");
  }
  if (!proxy.set32(kPmcDebug, kPmcWriteUnmask) || !proxy.set32(kSysIso, kIsolation) ||
      !proxy.clear32(kSysIso, kEfusePowerHigh)) return failure(error, "isolation preparation failed");
  std::this_thread::sleep_for(1ms);
  if (!proxy.clear32(kSysIso, kEfusePowerLow) || !proxy.clear32(kPmcDebug, kPmcWriteUnmask) ||
      !proxy.set32(kGpioPullLow, bit(10) | bit(19))) return failure(error, "isolation setup failed");
  if (cut == 0) {
    std::array<std::uint8_t, 1> override{};
    if (read_efuse(proxy, kEfuseCutOffset, override) && (override[0] >> 4) != 0xf) cut = override[0] >> 4;
  }
  if (!proxy.clear32(kXtalConfig, bit(0)) ||
      (cut != 0 && (!proxy.set32(kLdoOn, bit(3)) || !proxy.set32(kAnalogOn, bit(3)))) ||
      !proxy.set32(kDmac, 0x7fff8000u) || !proxy.set32(kCmac, 0x7000803fu) ||
      !proxy.clear32(kEeskPinmux, 0xf0) || !proxy.set32(kEeskPinmux, 0x10)) {
    return failure(error, "DMAC, CMAC or pin mux initialization failed");
  }
  return true;
}

bool rtl8851be_power_off(RegProxy &proxy, std::uint8_t cut, std::string &error) {
  if (!expected_board(proxy)) return failure(error, "power-off requires the E100105B register proxy");
  using namespace std::chrono_literals;
  const bool crystal_ok = program_xtal(proxy, {{0x90, 0x10, 0x10}, {0x90, 0x08, 0}, {0x90, 0x04, 0},
                                               {0x80, 0x01, 0}, {0x90, 0x80, 0x80}, {0x90, 0x02, 0},
                                               {0x90, 0x01, 0}});
  std::uint32_t status = 0;
  if (!proxy.set32(kXtalConfig, bit(0)) || !proxy.set32(kSysPower, kWlanOn) ||
      !proxy.clear32(kRfControl, kRfAfeDigital) || !proxy.clear8(kSysFunc, kBasebandResetRelease) ||
      !proxy.set32(kSysPower, kMacPowerOff) || !poll(proxy, kSysPower, kMacPowerOff, 0, 20ms, status) ||
      !proxy.write32(kLowPower, 0x0001a0b2)) return failure(error, "MAC power-off acknowledgement failed");
  const bool regulator_ok = cut == 0
      ? proxy.set32(kSysPower, bit(29)) && proxy.set32(kSysPower, bit(31)) &&
        proxy.set32(kLowPower, bit(9)) && proxy.set32(kLowPower, bit(17))
      : proxy.set32(kLdoOn, bit(3)) && proxy.set32(kAnalogOn, bit(3));
  const bool sleep_ok = proxy.set32(kSysPower, bit(10));
  return (crystal_ok && regulator_ok && sleep_ok) || failure(error, "power-off did not complete");
}

bool rtl8851be_start_download_rom(RegProxy &proxy, std::string &error) {
  if (!expected_board(proxy)) return failure(error, "ROM probe requires the E100105B register proxy");
  if (!initialize_firmware_queues(proxy, error)) return false;
  const bool ready = release_download_rom(proxy, error);
  if (!reset_wcpu(proxy)) return failure(error, "WCPU reset after ROM diagnostic failed");
  return ready;
}

bool rtl8851be_download_firmware(RegProxy &proxy, std::uint8_t cut,
                                const Rtl8851beCalibration &calibration,
                                const std::filesystem::path &directory, std::string &error, Rtl8851beRun run,
                                const std::atomic_bool *service_stop, const StaConfig *station_config) {
  if (!expected_board(proxy)) return failure(error, "firmware download requires the E100105B register proxy");
  FirmwareImage image;
  if (select_rtl8851be_firmware(directory, cut, image, &error) != FirmwareError::None) return false;
  if (std::ranges::any_of(image.sections, [](const auto &section) { return section.mssc != 0; })) {
    return failure(error, "firmware image requires a board-specific signature pool");
  }
  ElmImage tables;
  std::span<const ElmRegister> radio_settings;
  std::span<const ElmRegister> gain_settings;
  if (!phy_table(image, static_cast<std::uint32_t>(ElmId::RadioA)).empty()) {
    if (parse_elm(image, ElmParseOptions{calibration.rfe_type, cut, 0, false}, tables, &error) != ElmError::None)
      return false;
    const auto *radio = tables.selected_radio(0);
    if (!radio || radio->selected_entries.empty())
      return failure(error, "firmware has no RF path A settings for this board");
    radio_settings = radio->selected_entries;
    if (const auto *gain = tables.selected_element(ElmId::BbGain)) gain_settings = gain->selected_entries;
  }
  auto pool = std::make_unique<DmaPool>();
  if (!pool->init(32, kRtl8851beDmaPages, error, 1ull << 32)) return false;
  AxFirmwareRings rings;
  if (!rings.allocate(*pool)) return failure(error, "could not allocate the firmware DMA buffers below 4 GiB");
  if (!initialize_firmware_queues(proxy, error)) return false;
  // Arm the kernel-side stop before publishing any DMA address to the card.
  if (!proxy.set_close_ops({{kPcieStop, kStopAllDma, 2}, {kPcieInit, kTxHciEnable | kRxHciEnable, 3},
                            {kMacHciFunc, 3, 3}, {kCmac, kCmacTxRx, 3}, {kRfControl, kRfAfeDigital, 3}})) {
    return failure(error, "could not arm the PCIe DMA shutdown on proxy close");
  }
  const bool ready = transfer_wcpu_image(proxy, rings, image, calibration, radio_settings, gain_settings,
                                         error, run, service_stop, station_config);
  const bool stopped = stop_pcie_dma(proxy);
  const bool gates_closed = proxy.clear32(kMacHciFunc, 3);
  if (!stopped) {
    // As in the RTL8922AE backend, do not release pinned pages early if the
    // card did not acknowledge the stop. Keep the proxy close stop armed.
    static_cast<void>(pool.release());
    return failure(error, "firmware DMA stop did not acknowledge; restoring the card is required");
  }
  const bool reset = reset_wcpu(proxy);
  if (!proxy.clear32(kHciOption, kWakePcie) || !proxy.set_close_ops({}) || !reset || !gates_closed) {
    return failure(error, "firmware DMA stopped, but WCPU cleanup did not complete");
  }
  return ready;
}

std::optional<Rtl8851beCalibration> read_rtl8851be_calibration(RegProxy &proxy, std::string &error) {
  if (!expected_board(proxy)) {
    failure(error, "calibration requires the E100105B register proxy");
    return std::nullopt;
  }
  std::array<std::uint8_t, kRtl8851bePhysicalEfuseSize> bytes;
  if (!read_efuse(proxy, 0, bytes)) {
    failure(error, "eFuse hardware read failed");
    return std::nullopt;
  }
  auto calibration = decode_rtl8851be_efuse(bytes);
  if (!calibration) {
    failure(error, "eFuse did not contain a valid PCIe calibration map");
    return std::nullopt;
  }
  std::array<std::uint8_t, kRtl8851bePhycapSize> phycap_bytes;
  if (!read_efuse(proxy, kRtl8851bePhycapAddress, phycap_bytes)) {
    failure(error, "could not read the physical PHY calibration bank");
    return std::nullopt;
  }
  const auto phycap = decode_rtl8851be_phycap(phycap_bytes);
  if (!phycap) {
    failure(error, "physical PHY calibration bank did not decode");
    return std::nullopt;
  }
  calibration->phycap = *phycap;
  return calibration;
}

} // namespace rtw89
