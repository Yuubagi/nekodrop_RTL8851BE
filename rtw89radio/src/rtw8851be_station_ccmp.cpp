// SPDX-License-Identifier: GPL-2.0-only
#include "rtw8851be_station_ccmp.h"

#include "crypto.h"

#include <algorithm>

namespace rtw89 {
namespace {
constexpr uint64_t kMaxPn = (uint64_t{1} << 48) - 1;
}

void Rtl8851beStationCcmp::KeyState::clear() {
  key.clear();
  digest.fill(0);
  tx_pn = 0;
  rx_pn.fill(0);
}

bool Rtl8851beStationCcmp::install(bool group, unsigned index, const uint8_t key[16],
                                   uint64_t receive_sequence) {
  if ((!group && index != 0) || index >= groups_.size() || receive_sequence > kMaxPn) return false;
  std::array<uint8_t, 32> digest{};
  if (!crypto::sha256(key, 16, digest.data())) return false;
  auto &state = group ? groups_[index] : pairwise_;
  if (state.key.valid() && state.digest == digest) {
    for (auto &pn : state.rx_pn) pn = std::max(pn, receive_sequence);
    return true;
  }
  if (group && std::ranges::any_of(groups_, [&](const KeyState &other) {
        return other.key.valid() && other.digest == digest;
      })) return false;
  state.clear();
  if (!state.key.set(key)) return false;
  state.digest = digest;
  state.rx_pn.fill(receive_sequence);
  return true;
}

void Rtl8851beStationCcmp::clear() {
  pairwise_.clear();
  for (auto &group : groups_) group.clear();
}

bool Rtl8851beStationCcmp::seal(std::span<const uint8_t> frame, std::vector<uint8_t> &output) {
  if (frame.size() < 24 || (frame[0] & 0x0c) != 0x08 ||
      !pairwise_.key.valid() || pairwise_.tx_pn == kMaxPn) return false;
  return pairwise_.key.seal(frame.data(), frame.size(), ++pairwise_.tx_pn, 0, output);
}

bool Rtl8851beStationCcmp::open(std::span<const uint8_t> frame, std::vector<uint8_t> &output) {
  const auto header = ccmp::header_len(frame.data(), frame.size());
  if (!header || (frame[0] & 0x0c) != 0x08 || (frame[1] & 0x43) != 0x42 ||
      frame.size() < header + ccmp::kHeaderLen + ccmp::kMicLen) return false;
  const auto *ccmp_header = frame.data() + header;
  if (ccmp_header[2] != 0 || (ccmp_header[3] & 0x3f) != 0x20) return false;
  const auto index = ccmp_header[3] >> 6;
  const bool group = (frame[4] & 1) != 0;
  if (!group && index != 0) return false;
  auto &state = group ? groups_[index] : pairwise_;
  const unsigned priority = (frame[0] & 0x80) ? frame[24] & 0x0f : 16;
  const auto pn = ccmp::packet_number(ccmp_header);
  if (pn <= state.rx_pn[priority] || !state.key.open(frame.data(), frame.size(), output)) return false;
  state.rx_pn[priority] = pn;
  return true;
}

} // namespace rtw89
