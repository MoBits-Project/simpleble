#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>

#include "simplecble/types.h"

// Only the data provider is faked. The production C wrapper is included below
// directly from src/peripheral.cpp by run.py, with the real public output type.
namespace SimpleBLE {
using ByteArray = std::string;
struct Peripheral {
    std::map<uint16_t, ByteArray> values;
    bool throw_on_read = false;
    size_t reads = 0;
    std::map<uint16_t, ByteArray> manufacturer_data() {
        ++reads;
        if (throw_on_read) throw std::runtime_error("provider unavailable");
        return values;
    }
};
} // namespace SimpleBLE

static size_t attempted_copy = 0;
static bool blocked_overflow = false;

#ifdef MOBITS_MONITOR_COPY
// Baseline reproduction must not actually execute an out-of-bounds write.
// Oversized memcpy attempts are recorded and refused by this test-only shim.
static void* monitored_memcpy(void* destination, const void* source, size_t size) {
    attempted_copy = size;
    if (size > sizeof(simpleble_manufacturer_data_t{}.data)) {
        blocked_overflow = true;
        return destination;
    }
    return std::memcpy(destination, source, size);
}
#define memcpy monitored_memcpy
#endif

#include "manufacturer_data_get.inc"

#ifdef MOBITS_MONITOR_COPY
#undef memcpy
#endif

struct GuardedOutput {
    std::array<unsigned char, 32> before;
    simpleble_manufacturer_data_t output;
    std::array<unsigned char, 32> after;
};

static void require(bool condition, const char* label, size_t length = 0) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s (length=%zu, attempted_copy=%zu, blocked_overflow=%s)\n",
                     label, length, attempted_copy, blocked_overflow ? "true" : "false");
        std::exit(1);
    }
}

static void fill(GuardedOutput& guarded) {
    std::memset(&guarded, 0xA5, sizeof(guarded));
    attempted_copy = 0;
    blocked_overflow = false;
}

static void require_canaries(const GuardedOutput& guarded, size_t length = 0) {
    auto sentinel = [](unsigned char value) { return value == 0xA5; };
    require(std::all_of(guarded.before.begin(), guarded.before.end(), sentinel), "prefix canary", length);
    require(std::all_of(guarded.after.begin(), guarded.after.end(), sentinel), "suffix canary", length);
}

static void test_lengths() {
    // Exercise refusal first. Use --monitor-copy for a known vulnerable old
    // source so its rejected-copy assertion can fail without executing UB.
    for (size_t length : {size_t{28}, size_t{255}, size_t{0}, size_t{13}, size_t{27}}) {
        SimpleBLE::Peripheral peripheral;
        SimpleBLE::ByteArray bytes(length, '\0');
        for (size_t i = 0; i < length; ++i) bytes[i] = static_cast<char>((i * 17 + 9) & 0xFF);
        peripheral.values.emplace(0xE502, bytes);
        GuardedOutput guarded;
        fill(guarded);
        simpleble_manufacturer_data_t snapshot;
        std::memcpy(&snapshot, &guarded.output, sizeof(snapshot));
        const auto result = simpleble_peripheral_manufacturer_data_get(&peripheral, 0, &guarded.output);
        if (length > sizeof(guarded.output.data)) {
            // Assert refusal before comparing output. With the monitor, old
            // source exposes its SUCCESS and oversized attempt without UB.
            require(result == SIMPLEBLE_FAILURE, "oversized payload must be refused", length);
            require(std::memcmp(&snapshot, &guarded.output, sizeof(snapshot)) == 0,
                    "rejection must preserve every output byte", length);
            require(!blocked_overflow, "production must reject before memcpy", length);
        } else {
            require(result == SIMPLEBLE_SUCCESS, "supported payload length", length);
            require(guarded.output.manufacturer_id == 0xE502, "manufacturer id", length);
            require(guarded.output.data_length == length, "exact payload length", length);
            require(std::memcmp(guarded.output.data, bytes.data(), length) == 0, "exact payload bytes", length);
            for (size_t i = length; i < sizeof(guarded.output.data); ++i) {
                require(guarded.output.data[i] == 0xA5, "unused output remains untouched", length);
            }
        }
        require_canaries(guarded, length);
        require(peripheral.reads == 1, "provider read count", length);
    }
}

static void test_invalid_arguments_and_provider_errors() {
    SimpleBLE::Peripheral peripheral;
    peripheral.values.emplace(0xE502, "data");
    GuardedOutput guarded;
    fill(guarded);
    simpleble_manufacturer_data_t snapshot;
    std::memcpy(&snapshot, &guarded.output, sizeof(snapshot));
    require(simpleble_peripheral_manufacturer_data_get(nullptr, 0, &guarded.output) == SIMPLEBLE_FAILURE, "null handle");
    require(simpleble_peripheral_manufacturer_data_get(&peripheral, 0, nullptr) == SIMPLEBLE_FAILURE, "null output");
    require(simpleble_peripheral_manufacturer_data_get(nullptr, 0, nullptr) == SIMPLEBLE_FAILURE, "both null");
    require(peripheral.reads == 0, "null arguments do not read provider");
    for (size_t index : {size_t{1}, size_t{2}, SIZE_MAX}) {
        require(simpleble_peripheral_manufacturer_data_get(&peripheral, index, &guarded.output) == SIMPLEBLE_FAILURE,
                "out-of-range index");
        require(std::memcmp(&snapshot, &guarded.output, sizeof(snapshot)) == 0, "bad index preserves output");
    }
    peripheral.values.clear();
    require(simpleble_peripheral_manufacturer_data_get(&peripheral, 0, &guarded.output) == SIMPLEBLE_FAILURE, "empty provider");
    peripheral.throw_on_read = true;
    require(simpleble_peripheral_manufacturer_data_get(&peripheral, 0, &guarded.output) == SIMPLEBLE_FAILURE, "provider exception");
    require(std::memcmp(&snapshot, &guarded.output, sizeof(snapshot)) == 0, "failure preserves output");
    require_canaries(guarded);
}

static void test_selected_entry_owns_the_length() {
    SimpleBLE::Peripheral peripheral;
    peripheral.values.emplace(0x004C, SimpleBLE::ByteArray(255, 'x'));
    peripheral.values.emplace(0xE502, SimpleBLE::ByteArray(13, 'm'));
    GuardedOutput guarded;
    fill(guarded);
    require(simpleble_peripheral_manufacturer_data_get(&peripheral, 1, &guarded.output) == SIMPLEBLE_SUCCESS,
            "valid second entry after oversized first entry");
    require(guarded.output.manufacturer_id == 0xE502 && guarded.output.data_length == 13,
            "selected entry metadata");
    for (size_t i = 0; i < 13; ++i) require(guarded.output.data[i] == 'm', "selected entry data");
    require_canaries(guarded);
}

int main() {
    test_lengths();
    test_invalid_arguments_and_provider_errors();
    test_selected_entry_owns_the_length();
    std::puts("manufacturer_data_get: PASS (0/13/27 accepted; 28/255 refused; canaries, null/index/provider/selection cases)");
}
