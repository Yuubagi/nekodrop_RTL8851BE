// SPDX-License-Identifier: BSD-3-Clause OR GPL-2.0-only
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace rtw89 {

inline constexpr std::size_t kRtl8851bePhysicalEfuseSize = 1216;
inline constexpr std::uint16_t kRtl8851bePhycapAddress = 0x580;
inline constexpr std::size_t kRtl8851bePhycapSize = 128;

struct Rtl8851bePhycap {
  std::array<std::int8_t, 8> tssi_trim{};
  std::optional<std::uint8_t> thermal_trim;
  std::optional<std::uint8_t> pa_bias_trim;
  // Linux rtw89_subband indices 0–4. Index 2 is unused.
  std::array<std::optional<std::int8_t>, 5> gain_compensation{};
  std::uint8_t adc_td = 0;
};

struct Rtl8851beCalibration {
  std::array<std::uint8_t, 6> mac{};
  std::array<char, 2> country{};
  std::uint8_t channel_plan = 0;
  std::uint8_t crystal_capacitance = 0;
  std::uint8_t rfe_type = 0;
  std::uint8_t thermal = 0;
  std::array<std::int8_t, 6> tssi_cck{};
  std::array<std::int8_t, 5> tssi_2ghz{};
  std::array<std::int8_t, 14> tssi_5ghz{};
  // 2 GHz CCK, 2 GHz OFDM, 5 GHz low/middle/high.
  std::array<std::optional<std::int8_t>, 5> rx_gain{};
  Rtl8851bePhycap phycap{};
};

// Interpret a complete dump of the PCIe chip's on-board calibration. This
// routine operates on bytes supplied by the caller and does no device I/O.
[[nodiscard]] std::optional<Rtl8851beCalibration> decode_rtl8851be_efuse(
    std::span<const std::uint8_t> physical);
[[nodiscard]] std::optional<Rtl8851bePhycap> decode_rtl8851be_phycap(
    std::span<const std::uint8_t> physical);

} // namespace rtw89
