#pragma once

namespace winrt {
enum class apartment_type { multi_threaded };
inline void init_apartment(apartment_type) {}
inline void uninit_apartment() {}
}  // namespace winrt
