// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "ccmp.h"

#include <array>
#include <span>

namespace rtw89 {

// This backend sends and receives raw MPDUs with no keys in firmware.
class Rtl8851beStationCcmp {
public:
  bool install(bool group, unsigned index, const uint8_t key[16], uint64_t receive_sequence = 0);
  void clear();
  bool seal(std::span<const uint8_t> frame, std::vector<uint8_t> &output);
  bool open(std::span<const uint8_t> frame, std::vector<uint8_t> &output);

private:
  struct KeyState {
    ccmp::Key key;
    std::array<uint8_t, 32> digest{};
    uint64_t tx_pn = 0;
    // A replay counter per QoS traffic identifier and one for non-QoS data.
    std::array<uint64_t, 17> rx_pn{};
    void clear();
  };
  KeyState pairwise_;
  std::array<KeyState, 4> groups_;
};

} // namespace rtw89
