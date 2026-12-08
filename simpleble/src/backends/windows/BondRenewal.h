#pragma once

#include <simpleble/Types.h>
#include <atomic>
#include <chrono>

namespace SimpleBLE::WinRT {

// Reserve one peripheral across its blocking connect or pairing call.
class ConnectionOperation {
  public:
    explicit ConnectionOperation(std::atomic<bool>& active) : active_(active), acquired_(!active_.exchange(true)) {}
    ~ConnectionOperation() {
        if (acquired_) active_.store(false);
    }

    ConnectionOperation(const ConnectionOperation&) = delete;
    ConnectionOperation& operator=(const ConnectionOperation&) = delete;

    explicit operator bool() const { return acquired_; }

  private:
    std::atomic<bool>& active_;
    const bool acquired_;
};

inline bool can_replace_bond(bool require_authenticated, bool is_paired, bool encryption_only) {
    // ConfirmOnly cannot supply the credentials for an authenticated bond.
    return !require_authenticated && is_paired && encryption_only;
}

template <class BeginUnpair, class WaitForUnpair, class Pair>
BondRenewalResult replace_bond(
    bool& pending, bool resume, BeginUnpair begin_unpair, WaitForUnpair wait_for_unpair, Pair pair,
    std::chrono::steady_clock::time_point window_deadline = (std::chrono::steady_clock::time_point::max)()) {
    if (!resume) {
        if (std::chrono::steady_clock::now() >= window_deadline) return BondRenewalResult::Refused;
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
