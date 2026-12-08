#include <gtest/gtest.h>

#include "../../src/backends/windows/BondRenewal.h"
#include "../../src/backends/windows/MtaManager.h"

#include <chrono>

namespace {

using namespace std::chrono_literals;
using SimpleBLE::BondRenewalResult;
using SimpleBLE::WinRT::ConnectionOperation;
using SimpleBLE::WinRT::MtaManager;
using SimpleBLE::WinRT::replace_bond;

class ScopedMtaMode {
  public:
    explicit ScopedMtaMode(bool managed) { SimpleBLE::Config::WinRT::experimental_use_own_mta_apartment = managed; }
    ~ScopedMtaMode() { SimpleBLE::Config::WinRT::experimental_use_own_mta_apartment = previous_mode_; }

  private:
    const bool previous_mode_ = SimpleBLE::Config::WinRT::experimental_use_own_mta_apartment;
};

void expect_gatt_to_progress_during_consent(bool managed) {
    const ScopedMtaMode mode(managed);
    auto& mta = MtaManager::get();
    std::atomic<bool> target_active{false};
    std::promise<void> consent_requested, release_consent;
    auto requested = consent_requested.get_future();
    auto released = release_consent.get_future();
    auto renewal = std::async(std::launch::async, [&] {
        ConnectionOperation target(target_active);
        EXPECT_TRUE(target);
        return mta.execute_on_separate_mta<BondRenewalResult>([&] {
            bool pending = false;
            return replace_bond(
                pending, false, [] { return 0; }, [](int) { return true; },
                [&] {
                    consent_requested.set_value();
                    return released.wait_for(2s) == std::future_status::ready;
                });
        });
    });

    EXPECT_EQ(requested.wait_for(1s), std::future_status::ready);
    EXPECT_FALSE(ConnectionOperation(target_active));
    auto write = std::async(std::launch::async, [&] { return mta.execute_sync<bool>([] { return true; }); });
    const auto write_status = write.wait_for(500ms);
    EXPECT_EQ(renewal.wait_for(0ms), std::future_status::timeout);
    release_consent.set_value();

    EXPECT_EQ(write_status, std::future_status::ready);
    EXPECT_TRUE(write.get());
    EXPECT_EQ(renewal.get(), BondRenewalResult::Completed);
    EXPECT_TRUE(ConnectionOperation(target_active));
}

void expect_wait_refused_from_serialized_callback(bool managed) {
    const ScopedMtaMode mode(managed);
    auto& mta = MtaManager::get();
    mta.execute_sync([&] { EXPECT_THROW(mta.execute_on_separate_mta<bool>([] { return true; }), std::logic_error); });
}

}  // namespace

TEST(BondRenewalMta, ManagedGattWriteProgressesDuringConsent) { expect_gatt_to_progress_during_consent(true); }

TEST(BondRenewalMta, InlineGattWriteProgressesDuringConsent) { expect_gatt_to_progress_during_consent(false); }

TEST(BondRenewalMta, ManagedCallbackCannotWaitForConsent) { expect_wait_refused_from_serialized_callback(true); }

TEST(BondRenewalMta, InlineCallbackCannotWaitForConsent) { expect_wait_refused_from_serialized_callback(false); }
