// SPDX-License-Identifier: BSD-3-Clause OR GPL-2.0-only
#pragma once

#include "rtw8851be_efuse.h"

#include <filesystem>
#include <string>
#include <atomic>

class RegProxy;
struct StaConfig;

namespace rtw89 {

inline constexpr unsigned kRtl8851beRxEntries = 8;
inline constexpr unsigned kRtl8851beDmaPages = 12 + 2 * kRtl8851beRxEntries;
enum class Rtl8851beRun { Diagnostics, JapanTx, JapanRadioLink, JapanIndoorRadioLink };

[[nodiscard]] bool rtl8851be_power_on(RegProxy &proxy, std::uint8_t &cut, std::string &error);
[[nodiscard]] bool rtl8851be_power_off(RegProxy &proxy, std::uint8_t cut, std::string &error);
// Boots the WCPU download ROM with PCIe DMA held off. No firmware is sent.
[[nodiscard]] bool rtl8851be_start_download_rom(RegProxy &proxy, std::string &error);
// Download WCPU firmware through the isolated channel 12 ring, then stop DMA.
[[nodiscard]] bool rtl8851be_download_firmware(RegProxy &proxy, std::uint8_t cut,
                                               const Rtl8851beCalibration &calibration,
                                               const std::filesystem::path &directory,
                                               std::string &error, Rtl8851beRun run = Rtl8851beRun::Diagnostics,
                                               const std::atomic_bool *service_stop = nullptr,
                                               const StaConfig *station_config = nullptr);
[[nodiscard]] std::optional<Rtl8851beCalibration> read_rtl8851be_calibration(
    RegProxy &proxy, std::string &error);

} // namespace rtw89
