#pragma once

#include <cstdint>

namespace SimpleBLE::WinRT {

constexpr bool needs_link_security(uint8_t att_error) {
    // ATT Insufficient Authentication and Insufficient Encryption. Permission
    // errors, key-size policy mismatches and transport errors are separate.
    return att_error == 0x05 || att_error == 0x0f;
}

}  // namespace SimpleBLE::WinRT
