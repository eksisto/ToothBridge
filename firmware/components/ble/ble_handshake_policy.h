#ifndef BLE_HANDSHAKE_POLICY_H
#define BLE_HANDSHAKE_POLICY_H

#include "StateManager.h"

namespace toothpaste {

// Outcome of a rejected suite-2 handshake message. A new pairing stays in
// PAIRING so the peer can retry without another long-press; every other state
// drops the link as before.
enum class Suite2RejectAction {
  kStayInPairing,
  kDrop,
};

constexpr Suite2RejectAction suite2RejectAction(DeviceState current)
{
  return current == PAIRING ? Suite2RejectAction::kStayInPairing
                            : Suite2RejectAction::kDrop;
}

// Always reset the in-progress handshake first; only drop when the current
// state calls for it. Returns true when the caller should drop.
template <typename ResetFn, typename DropFn>
inline bool applySuite2Reject(DeviceState current, ResetFn reset, DropFn drop)
{
  reset();
  if (suite2RejectAction(current) == Suite2RejectAction::kStayInPairing) {
    return false;
  }
  drop();
  return true;
}

}  // namespace toothpaste

#endif  // BLE_HANDSHAKE_POLICY_H
