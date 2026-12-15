// SPDX-License-Identifier: BSD-3-Clause OR GPL-2.0-only
#include "rtw8851be_efuse.h"

#include <algorithm>

namespace rtw89 {
namespace {

std::int8_t signed_nibble(std::uint8_t nibble) {
  return static_cast<std::int8_t>(nibble < 8 ? nibble : nibble - 16);
}

} // namespace

std::optional<Rtl8851beCalibration> decode_rtl8851be_efuse(std::span<const std::uint8_t> physical) {
  // Linux rtw89 efuse.c, rtw8851b_chip_info and struct rtw8851b_efuse.
  constexpr std::size_t kLogicalSize = 2048;
  constexpr std::size_t kSecurityControlBytes = 4;
  if (physical.size() != kRtl8851bePhysicalEfuseSize) return std::nullopt;
  physical = physical.subspan(kSecurityControlBytes, physical.size() - 2 * kSecurityControlBytes);

  std::array<std::uint8_t, kLogicalSize> logical;
  logical.fill(0xff);
  while (!physical.empty() && physical.front() != 0xff) {
    if (physical.size() < 2) return std::nullopt;
    const auto high = physical[0];
    const auto low = physical[1];
    if (low == 0xff) break;
    const auto block = static_cast<std::size_t>(((high & 0x0fu) << 4) | (low >> 4));
    physical = physical.subspan(2);
    for (std::size_t word = 0; word < 4; ++word) {
      if (low & (1u << word)) continue;
      if (physical.size() < 2) return std::nullopt;
      std::copy_n(physical.begin(), 2, logical.begin() + block * 8 + word * 2);
      physical = physical.subspan(2);
    }
  }

  Rtl8851beCalibration result;
  // The PCIe address begins at 0x400. The USB variant has a different layout.
  std::copy_n(logical.begin() + 0x400, result.mac.size(), result.mac.begin());
  if ((result.mac[0] & 1u) || std::ranges::all_of(result.mac, [](auto byte) { return byte == 0; })) {
    return std::nullopt;
  }
  result.channel_plan = logical[0x2b8];
  result.crystal_capacitance = logical[0x2b9];
  result.rfe_type = logical[0x2ca];
  std::copy_n(logical.begin() + 0x2cb, result.country.size(), result.country.begin());
  result.thermal = logical[0x2d0];
  std::copy_n(logical.begin() + 0x210, result.tssi_cck.size(), result.tssi_cck.begin());
  std::copy_n(logical.begin() + 0x216, result.tssi_2ghz.size(), result.tssi_2ghz.begin());
  std::copy_n(logical.begin() + 0x222, result.tssi_5ghz.size(), result.tssi_5ghz.begin());
  constexpr std::array<std::size_t, 5> kGainOffsets{0x2d6, 0x2d4, 0x2d8, 0x2da, 0x2dc};
  for (std::size_t i = 0; i < kGainOffsets.size(); ++i) {
    const auto gain = logical[kGainOffsets[i]];
    if (gain == 0xff) continue;
    result.rx_gain[i] = signed_nibble(gain >> 4);
  }
  return result;
}

std::optional<Rtl8851bePhycap> decode_rtl8851be_phycap(std::span<const std::uint8_t> physical) {
  if (physical.size() != kRtl8851bePhycapSize) return std::nullopt;
  const auto read = [&](std::uint16_t address) { return physical[address - kRtl8851bePhycapAddress]; };

  // rtw8851b_read_phycap() reads these offsets directly in the physical bank.
  Rtl8851bePhycap result;
  for (std::uint16_t i = 0; i < result.tssi_trim.size(); ++i) {
    result.tssi_trim[i] = static_cast<std::int8_t>(read(0x5d6 - i));
  }
  if (std::ranges::all_of(result.tssi_trim, [](std::int8_t trim) { return trim == -1; }))
    result.tssi_trim.fill(0);

  const auto thermal = read(0x5df);
  if (thermal != 0xff) result.thermal_trim = thermal;
  const auto pa_bias = read(0x5de);
  if (pa_bias != 0xff) result.pa_bias_trim = pa_bias;
  constexpr std::array<std::uint16_t, 5> kGainAddresses{0x5bb, 0x5ba, 0, 0x5b9, 0x5b8};
  for (std::size_t i = 0; i < kGainAddresses.size(); ++i) {
    if (kGainAddresses[i] == 0) continue;
    const auto gain = read(kGainAddresses[i]);
    if (gain != 0xff) result.gain_compensation[i] = signed_nibble(gain & 0xf);
  }
  result.adc_td = read(0x5af) & 0x1f;
  return result;
}

} // namespace rtw89
