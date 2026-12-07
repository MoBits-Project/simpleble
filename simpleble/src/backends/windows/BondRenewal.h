#pragma once

#include <simpleble/Types.h>

namespace SimpleBLE::WinRT {

inline bool can_replace_bond(bool require_authenticated, bool is_paired, bool encryption_only) {
    // ConfirmOnly cannot supply the credentials for an authenticated bond.
    return !require_authenticated && is_paired && encryption_only;
}

template <class BeginUnpair, class WaitForUnpair, class Pair>
BondRenewalResult replace_bond(bool& pending, bool resume, BeginUnpair begin_unpair, WaitForUnpair wait_for_unpair,
                               Pair pair) {
    if (!resume) {
        // Once the OS accepts an unpair request, a timeout can leave the
        // outcome unknown. Keep recovery available until we know it failed.
        const auto operation = begin_unpair();
        pending = true;
        if (!wait_for_unpair(operation)) {
            pending = false;
            return BondRenewalResult::Refused;
        }
    }
    if (!pair()) return BondRenewalResult::Pending;
    pending = false;
    return BondRenewalResult::Completed;
}

}  // namespace SimpleBLE::WinRT
