#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <iostream>

#include <simpleble/Utils.h>

#include "../../src/backends/windows/GattSecurity.h"

TEST(GattSecurity, SeparatesLinkSecurityFromOtherAttErrors) {
    for (unsigned error = 0; error <= UINT8_MAX; ++error) {
        EXPECT_EQ(SimpleBLE::WinRT::needs_link_security(static_cast<uint8_t>(error)),
                  error == 0x05 || error == 0x0f);
    }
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
