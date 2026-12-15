// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "awdl_schedule.h"

#include <array>

namespace rtw89 {

inline constexpr uint64_t kAxPeerHoldUs = 5000000;
inline constexpr uint64_t kAxRetuneLeadUs = 6000;
// Include the AP power-save ACK and the measured cross-band retune before the slot.
inline constexpr uint64_t kAxCrossBandRetuneLeadUs = 42000;
inline constexpr uint64_t kAxSendGuardUs = 4000;

inline bool ax_peer_schedule_usable(const awdl_sched::PeerSchedule &peer, uint64_t now) {
  return peer.valid && peer.eawUS > 2 * kAxSendGuardUs &&
         now >= peer.heardUS && now - peer.heardUS <= kAxPeerHoldUs;
}

inline bool ax_peer_window(const awdl_sched::PeerSchedule &peer, uint64_t now, bool transmitting,
                           uint64_t retune_lead_us = kAxRetuneLeadUs) {
  uint64_t into = 0;
  const auto entry = peer.eawAt(now, &into);
  if (!transmitting) {
    return peer.presentInEntry(entry) ||
           (peer.eawUS - into <= retune_lead_us && peer.presentInEntry(entry + 1));
  }
  return peer.presentInEntry(entry) &&
         (into >= kAxSendGuardUs || peer.presentInEntry(entry - 1)) &&
         (peer.eawUS - into > kAxSendGuardUs || peer.presentInEntry(entry + 1));
}

inline std::array<uint8_t, 16> ax_router_entries(const awdl_sched::PeerSchedule &peer, uint32_t peer_entry,
                                                uint32_t local_entry) {
  std::array<uint8_t, 16> router{};
  for (unsigned i = 0; i < router.size(); ++i) {
    router[(local_entry + i) % router.size()] = !peer.presentInEntry(peer_entry + i);
  }
  return router;
}

} // namespace rtw89
