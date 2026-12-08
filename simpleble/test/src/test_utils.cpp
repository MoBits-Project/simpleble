#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <iostream>
#include <stdexcept>

#include <simpleble/Utils.h>

#include "../../src/backends/windows/BondRenewal.h"
#include "../../src/backends/windows/GattSecurity.h"

TEST(GattSecurity, SeparatesLinkSecurityFromOtherAttErrors) {
    for (unsigned error = 0; error <= UINT8_MAX; ++error) {
        EXPECT_EQ(SimpleBLE::WinRT::needs_link_security(static_cast<uint8_t>(error)),
                  error == 0x05 || error == 0x0f);
    }
}

TEST(BondRenewal, RequiresAnExistingEncryptionOnlyBondAndNoAuthenticationRequirement) {
    using SimpleBLE::WinRT::can_replace_bond;
    EXPECT_TRUE(can_replace_bond(false, true, true));
    EXPECT_FALSE(can_replace_bond(true, true, true));
    EXPECT_FALSE(can_replace_bond(false, false, false));
    EXPECT_FALSE(can_replace_bond(false, true, false));
}

TEST(BondRenewal, CompletesOrReportsRemovalRefusalWithoutPairing) {
    using SimpleBLE::BondRenewalResult;
    using SimpleBLE::WinRT::replace_bond;
    bool pending = false;
    unsigned pair_calls = 0;
    const auto begin = [] { return 1; };
    const auto pair = [&] {
        ++pair_calls;
        return true;
    };
    EXPECT_THROW(
        replace_bond(
            pending, false, []() -> int { throw std::runtime_error("Access denied"); }, [](int) { return true; }, pair),
        std::runtime_error);
    EXPECT_FALSE(pending);
    EXPECT_EQ(replace_bond(pending, false, begin, [](int) { return false; }, pair), BondRenewalResult::Refused);
    EXPECT_FALSE(pending);
    EXPECT_EQ(pair_calls, 0u);
    EXPECT_EQ(replace_bond(pending, false, begin, [](int) { return true; }, pair), BondRenewalResult::Completed);
    EXPECT_FALSE(pending);
    EXPECT_EQ(pair_calls, 1u);
}

TEST(BondRenewal, ExpiredAdvertisementRefusesBeforeRemovingTheBond) {
    using SimpleBLE::BondRenewalResult;
    using SimpleBLE::WinRT::replace_bond;
    bool pending = false;
    unsigned unpair_calls = 0;
    const auto begin = [&] { return ++unpair_calls; };
    const auto success = [](auto...) { return true; };
    EXPECT_EQ(replace_bond(pending, false, begin, success, success, std::chrono::steady_clock::now()),
              BondRenewalResult::Refused);
    EXPECT_EQ(unpair_calls, 0u);
    EXPECT_FALSE(pending);
}

TEST(BondRenewal, ResumesAfterCancellationOrTimeoutWithoutRemovingAgain) {
    using SimpleBLE::BondRenewalResult;
    using SimpleBLE::WinRT::replace_bond;
    bool pending = false;
    unsigned unpair_calls = 0;
    const auto begin = [&] {
        ++unpair_calls;
        return 1;
    };
    const auto removed = [](int) { return true; };
    const auto paired = [] { return true; };
    EXPECT_EQ(replace_bond(pending, false, begin, removed, [] { return false; }), BondRenewalResult::Pending);
    EXPECT_TRUE(pending);
    EXPECT_THROW(
        replace_bond(pending, true, begin, removed, []() -> bool { throw std::runtime_error("Pair timeout"); }),
        std::runtime_error);
    EXPECT_TRUE(pending);
    EXPECT_EQ(replace_bond(pending, true, begin, removed, paired), BondRenewalResult::Completed);
    EXPECT_FALSE(pending);
    EXPECT_EQ(unpair_calls, 1u);

    EXPECT_THROW(replace_bond(
                     pending, false, begin, [](int) -> bool { throw std::runtime_error("Unpair timeout"); }, paired),
                 std::runtime_error);
    EXPECT_TRUE(pending);
    EXPECT_EQ(replace_bond(pending, true, begin, removed, paired), BondRenewalResult::Completed);
    EXPECT_FALSE(pending);
    EXPECT_EQ(unpair_calls, 2u);
}

TEST(Utils, GetOS) {
    switch (SimpleBLE::get_operating_system()) {
        case SimpleBLE::OperatingSystem::WINDOWS:
            std::cout << "Windows" << std::endl;
            break;
        case SimpleBLE::OperatingSystem::LINUX:
            std::cout << "Linux" << std::endl;
            break;
        case SimpleBLE::OperatingSystem::MACOS:
            std::cout << "MacOS" << std::endl;
            break;
    }
}

TEST(Utils, GetSimpleBLEVersion) {
    std::cout << "SimpleBLE version: " << SimpleBLE::get_simpleble_version() << std::endl;
}
