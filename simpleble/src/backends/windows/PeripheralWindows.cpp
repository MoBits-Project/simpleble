// This weird pragma is required for the compiler to properly include the necessary namespaces.
#pragma comment(lib, "windowsapp")

#include "PeripheralWindows.h"
#include "BondRenewal.h"
#include "CommonUtils.h"
#include "GattSecurity.h"
#include "MtaManager.h"
#include "Utils.h"

#include "../common/CharacteristicBase.h"
#include "../common/DescriptorBase.h"
#include "../common/ServiceBase.h"
#include "simpleble/Characteristic.h"
#include "simpleble/Descriptor.h"
#include "simpleble/Service.h"

#include <simpleble/Exceptions.h>
#include <simpleble/Config.h>

#include "winrt/Windows.Foundation.Collections.h"
#include "winrt/Windows.Foundation.h"
#include "winrt/Windows.Devices.Enumeration.h"
#include "winrt/Windows.Storage.Streams.h"
#include "winrt/base.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <string_view>
#include <thread>

using namespace SimpleBLE;
using namespace SimpleBLE::WinRT;
using namespace std::chrono_literals;

namespace {

// Three live discovery attempts have two waits between them. Deriving the
// attempt count from the schedule makes a final-failure out-of-bounds read
// impossible when the backoff list changes.
constexpr std::array<int, 2> kGattDiscoveryBackoffMs = {150, 300};
constexpr size_t kGattDiscoveryMaxAttempts = kGattDiscoveryBackoffMs.size() + 1;
static_assert(kGattDiscoveryMaxAttempts == 3, "GATT discovery retry contract changed");
constexpr uint32_t kConnectOperationTimeoutMs = 3000;
constexpr uint32_t kBondPairingTimeoutMs = 30000;

template <class Result>
bool gatt_requires_link_security(const Result& result) {
    if (result.Status() != GattCommunicationStatus::ProtocolError) return false;
    const auto error = result.ProtocolError();
    return error && needs_link_security(error.Value());
}

}  // namespace

PeripheralWindows::PeripheralWindows(BluetoothLEDevice device) {
    device_ = device;
    identifier_ = winrt::to_string(device.Name());
    address_ = _mac_address_to_str(device.BluetoothAddress());
    address_type_ = BluetoothAddressType::PUBLIC;

    // NOTE: We're assuming that the device is connectable, as this constructor is only called
    // when the device has paired in the past.
    connectable_ = true;
}

PeripheralWindows::PeripheralWindows(advertising_data_t advertising_data) {
    address_type_ = advertising_data.address_type;
    identifier_ = advertising_data.identifier;
    address_ = advertising_data.mac_address;
    rssi_ = advertising_data.rssi;
    tx_power_ = advertising_data.tx_power;
    manufacturer_data_ = advertising_data.manufacturer_data;
    service_data_ = advertising_data.service_data;
    connectable_ = advertising_data.connectable;
}

PeripheralWindows::~PeripheralWindows() {
    BluetoothLEDevice device = nullptr;
    uint64_t generation = 0;
    bool needs_finalization = false;
    {
        std::lock_guard<std::mutex> lock(disconnection_mutex_);
        device = device_;
        generation = connection_generation_;
        needs_finalization = device_ != nullptr || connection_status_changed_token_ ||
                             connection_params_changed_token_ || preferred_connection_params_request_ != nullptr ||
                             !gatt_map_.empty();
    }
    // If the event callback released the final shared_ptr on the backend MTA,
    // it has already detached every WinRT object. Avoid recursively submitting
    // execute_sync to that same worker thread.
    if (!needs_finalization) return;

    // ConnectionStatusChanged captures only a weak_ptr and promotes it for the
    // full callback, so no callback can overlap object destruction. Still run
    // the common finalizer to revoke the token before releasing WinRT objects.
    MtaManager::get().execute_sync(
        [this, device, generation]() { _finalize_connection_locked_mta(device, generation, false); });
}

void* PeripheralWindows::underlying() const {
    return reinterpret_cast<void*>(const_cast<BluetoothLEDevice*>(&device_));
}

SimpleBLE::BluetoothAddressType PeripheralWindows::address_type() { return address_type_; }

std::string PeripheralWindows::identifier() { return identifier_; }

BluetoothAddress PeripheralWindows::address() { return address_; }

int16_t PeripheralWindows::rssi() { return rssi_; }

int16_t PeripheralWindows::tx_power() { return tx_power_; }

uint16_t PeripheralWindows::mtu() {
    if (!is_connected()) return 0;

    // The value provided by the MaxPduSize includes an extra 3 bytes from the GATT header
    // which needs to be removed.
    return mtu_ - 3;
}

void PeripheralWindows::update_advertising_data(advertising_data_t advertising_data) {
    if (advertising_data.identifier != "") {
        identifier_ = advertising_data.identifier;
    }
    rssi_ = advertising_data.rssi;
    tx_power_ = advertising_data.tx_power;
    address_type_ = advertising_data.address_type;
    manufacturer_data_ = advertising_data.manufacturer_data;

    advertising_data.service_data.merge(service_data_);
    service_data_ = advertising_data.service_data;
}

bool PeripheralWindows::is_disconnect_pending() const noexcept {
    return SimpleBLE::Config::WinRT::use_deferred_disconnect &&
           connection_state_ == ConnectionState::Disconnecting;
}

void PeripheralWindows::connect() {
    // Keep this backend alive if a user callback releases the frontend's last
    // shared handle while connect() is still publishing its result.
    const auto connect_lifetime = shared_from_this();
    (void)connect_lifetime;

    ConnectionOperation operation(connect_or_renew_active_);
    if (!operation) throw SimpleBLE::Exception::OperationFailed("Connection or bond renewal is already in progress");

    if (SimpleBLE::Config::WinRT::use_deferred_disconnect) {
        if (connection_state_ == ConnectionState::Disconnecting) {
            throw SimpleBLE::Exception::OperationFailed("Device is still disconnecting");
        }
        connection_state_ = ConnectionState::Connecting;
    }

    MtaManager::get().execute_sync([this]() {
        // Paired handles are tied to the owning radio. Reusing them avoids an
        // address lookup while Windows is still restoring the pairing record.
        BluetoothLEDevice device = nullptr;
        {
            std::lock_guard<std::mutex> lock(disconnection_mutex_);
            device = device_;
        }
        const bool reused_paired_handle = device != nullptr;
        if (!reused_paired_handle) {
            device = async_get_for(BluetoothLEDevice::FromBluetoothAddressAsync(_str_to_mac_address(address_)),
                                   kConnectOperationTimeoutMs);
        }
        {
            std::lock_guard<std::mutex> lock(disconnection_mutex_);
            device_ = device;
            ++connection_generation_;
        }

        // We intentionally do NOT pin a GattSession (via
        // GattSession::FromDeviceIdAsync + MaintainConnection(true)) here.
        // Pinning the session pre-connect caused GATT service discovery to
        // fail with status=Unreachable on second-launch reconnects: Windows
        // returned a session that was still in "MaintainConnection" mode from
        // the previous (now dead) process, and the underlying state machine
        // was stuck. service.Session().MaintainConnection(true) runs
        // only after successful discovery inside _attempt_connect(), preserving
        // the existing reconnect-safe behavior without a persistent member.
        // Dormant paired handles must establish GATT before requesting faster
        // parameters; requesting them early can stall wake/reconnect.
        if (!reused_paired_handle) {
            _reapply_preferred_connection_parameters_locked_mta();
        }
    });

    // Attempt GATT service discovery via Uncached mode, which is the only mode
    // that actually forces a live read from the peripheral and therefore the
    // only one whose success guarantees a usable connection.
    //
    // Cached mode was previously used as a fallback, but it gives a FALSE
    // success on reconnect: Windows returns the services from its local cache
    // (populated at pairing time) WITHOUT requiring the link to be live, so
    // _attempt_connect() returns true with a populated gatt_map_, the connect
    // callback fires and the first write may even succeed briefly — but the
    // connection is tentative, the CCCD write needed to enable notifications
    // then fails ("notify subscribe failed"), and the device disconnects soon
    // after. Relying on Uncached + retries keeps the success signal honest.
    //
    // Between retries we do one handle-reset (close and re-open the
    // BluetoothLEDevice). This clears stale state left behind by a
    // previous app process that didn't disconnect cleanly, which is the
    // dominant cause of the second-launch failure on certain BLE dongles.
    bool discovery_ok = false;
    bool link_security_failure = false;
    // Each uncached operation has a three-second bound. The two short waits
    // keep offline devices from monopolizing reconnect for a minute.
    for (size_t attempt = 0; attempt < kGattDiscoveryMaxAttempts; ++attempt) {
        if (_attempt_connect(false /* use_cached */, kConnectOperationTimeoutMs, link_security_failure)) {
            discovery_ok = true;
            break;
        }
        if (link_security_failure) break;

        // The final failed attempt has no following wait. Keep the guard
        // before indexing the backoff table.
        if (attempt == kGattDiscoveryBackoffMs.size()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(kGattDiscoveryBackoffMs.at(attempt)));

        // After 2 failures do a single handle-reset: close the current
        // BluetoothLEDevice, then re-acquire a fresh handle. This clears stale state
        // that a previous (non-graceful) app exit may have left in Windows.
        if (attempt == 1) {
            SIMPLEBLE_LOG_WARN(
                fmt::format("[{}] GATT discovery failing; resetting device handle",
                            address_));
            try {
                MtaManager::get().execute_sync([this]() {
                    BluetoothLEDevice previous_device = nullptr;
                    uint64_t previous_generation = 0;
                    {
                        std::lock_guard<std::mutex> lock(disconnection_mutex_);
                        previous_device = device_;
                        previous_generation = connection_generation_;
                    }
                    _finalize_connection_locked_mta(previous_device, previous_generation, false);
                    if (previous_device != nullptr) {
                        try {
                            previous_device.Close();
                        } catch (...) {
                        }
                    }
                    auto device = async_get_for(
                        BluetoothLEDevice::FromBluetoothAddressAsync(_str_to_mac_address(address_)),
                        kConnectOperationTimeoutMs);
                    {
                        std::lock_guard<std::mutex> lock(disconnection_mutex_);
                        device_ = device;
                        ++connection_generation_;
                        connection_state_ = ConnectionState::Connecting;
                    }
                    if (device == nullptr) return;
                    _reapply_preferred_connection_parameters_locked_mta();
                });
            } catch (...) {}
            // Extra settle time after the handle reset.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }

    if (!discovery_ok) {
        SIMPLEBLE_LOG_WARN(
            fmt::format("[{}] GATT service discovery failed after all retries", address_));
    }

    if (discovery_ok && is_connected()) {
        const bool status_monitor_active = MtaManager::get().execute_sync<bool>([this]() {
            BluetoothLEDevice connected_device = nullptr;
            uint64_t generation = 0;
            {
                std::lock_guard<std::mutex> lock(disconnection_mutex_);
                connected_device = device_;
                generation = connection_generation_;
            }
            if (connected_device == nullptr) return false;

            const auto weak_self = weak_from_this();
            auto token = connected_device.ConnectionStatusChanged(
                [weak_self, generation](const BluetoothLEDevice device, const auto /*args*/) {
                    try {
                        if (device.ConnectionStatus() == BluetoothConnectionStatus::Disconnected) {
                            if (auto self = weak_self.lock()) {
                                // Keep a strong owner on this event stack while the
                                // backend's MTA queue serializes cleanup with every
                                // GATT operation. MtaManager executes inline if the
                                // event was synchronously raised by its own worker.
                                MtaManager::get().execute_sync([self, device, generation]() {
                                    self->_finalize_connection_locked_mta(device, generation, true);
                                });
                            }
                        }
                    } catch (...) {
                        // Never propagate a projected WinRT exception across
                        // the OS event boundary. A later status query, explicit
                        // disconnect, or destruction still uses the same
                        // generation-checked finalizer.
                    }
                });

            bool current_generation = false;
            {
                std::lock_guard<std::mutex> lock(disconnection_mutex_);
                current_generation = generation == connection_generation_ && device_ != nullptr &&
                                     winrt::get_abi(device_) == winrt::get_abi(connected_device);
                if (current_generation) {
                    connection_status_changed_token_ = token;
                }
            }
            if (!current_generation) {
                // A disconnect raced registration. The event-side finalizer
                // already invalidated this generation, so only revoke the
                // just-created local subscription.
                try {
                    connected_device.ConnectionStatusChanged(token);
                } catch (...) {
                }
                return false;
            }

            // Reassert throughput preferences when Windows renegotiates the
            // interval. Both callbacks use weak owners and generation checks
            // so events from an old connection cannot affect a reconnect.
            try {
                auto parameters_token = connected_device.ConnectionParametersChanged(
                    [weak_self, generation](const BluetoothLEDevice device, const auto& /*args*/) {
                        try {
                            if (auto self = weak_self.lock()) {
                                MtaManager::get().execute_sync([self, device, generation]() {
                                    {
                                        std::lock_guard<std::mutex> lock(self->disconnection_mutex_);
                                        if (generation != self->connection_generation_ || self->device_ == nullptr ||
                                            winrt::get_abi(self->device_) != winrt::get_abi(device)) {
                                            return;
                                        }
                                    }
                                    self->_reapply_preferred_connection_parameters_locked_mta();
                                });
                            }
                        } catch (...) {
                        }
                    });
                {
                    std::lock_guard<std::mutex> lock(disconnection_mutex_);
                    current_generation = generation == connection_generation_ && device_ != nullptr;
                    if (current_generation) connection_params_changed_token_ = parameters_token;
                }
                if (!current_generation) {
                    connected_device.ConnectionParametersChanged(parameters_token);
                    return false;
                }
            } catch (...) {
                // Older Windows builds may not expose the preference API.
            }
            _reapply_preferred_connection_parameters_locked_mta();
            if (connected_device.ConnectionStatus() != BluetoothConnectionStatus::Connected) {
                _finalize_connection_locked_mta(connected_device, generation, true);
                return false;
            }
            if (SimpleBLE::Config::WinRT::use_deferred_disconnect) {
                // Publish Connected before leaving the same MTA-serialized
                // section used by the disconnect finalizer. Otherwise an
                // immediately queued disconnect could publish Disconnected,
                // only for the caller thread to overwrite it afterwards.
                connection_state_ = ConnectionState::Connected;
            }
            // Publish the success before this serialized section can run a
            // queued disconnect finalizer. This guarantees CONNECTED precedes
            // DISCONNECTED even when the link drops immediately after monitor
            // installation. execute_sync supports callback re-entry.
            SAFE_CALLBACK_CALL(callback_on_connected_);
            return true;
        });

        if (!status_monitor_active) {
            if (SimpleBLE::Config::WinRT::use_deferred_disconnect) {
                connection_state_ = ConnectionState::Disconnected;
            }
            throw SimpleBLE::Exception::OperationFailed("Device disconnected while installing the connection monitor.");
        }
    } else {
        if (SimpleBLE::Config::WinRT::use_deferred_disconnect) {
            connection_state_ = ConnectionState::Disconnected;
        }
        // Release the failed handle so the next retry starts clean. If we skip
        // this, Windows may leave it bound to a half-connected state.
        try {
            MtaManager::get().execute_sync([this]() {
                BluetoothLEDevice device = nullptr;
                uint64_t generation = 0;
                {
                    std::lock_guard<std::mutex> lock(disconnection_mutex_);
                    device = device_;
                    generation = connection_generation_;
                }
                _finalize_connection_locked_mta(device, generation, false);
                if (device != nullptr) {
                    try {
                        device.Close();
                    } catch (...) {
                    }
                }
            });
        } catch (...) {}

        if (link_security_failure) throw Exception::LinkSecurityFailure();
        const std::string msg = discovery_ok
            ? "Failed to connect to device."
            : "GATT service discovery failed (device may be reachable but services could not be enumerated).";
        throw SimpleBLE::Exception::OperationFailed(msg);
    }
}

void PeripheralWindows::disconnect() {
    BluetoothLEDevice device = nullptr;
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(disconnection_mutex_);
        device = device_;
        generation = connection_generation_;
    }

    if (device == nullptr) {
        if (SimpleBLE::Config::WinRT::use_deferred_disconnect) {
            connection_state_ = ConnectionState::Disconnected;
        }
        return;
    }

    if (SimpleBLE::Config::WinRT::use_deferred_disconnect) {
        // Deferred path
        if (connection_state_ == ConnectionState::Disconnecting ||
            connection_state_ == ConnectionState::Disconnected) {
            return;
        }

        connection_state_ = ConnectionState::Disconnecting;

        MtaManager::get().execute_sync(
            [device]() { device.Close(); });  // fire-and-forget – the 3 s delay still happens in background
    } else {
        // Blocking path
        MtaManager::get().execute_sync([device]() { device.Close(); });

        std::unique_lock<std::mutex> lock(disconnection_mutex_);
        if (disconnection_cv_.wait_for(
                lock, 10s, [this, generation] { return device_ == nullptr || connection_generation_ != generation; })) {
            // Disconnection successful
        } else {
            SIMPLEBLE_LOG_ERROR("Disconnection failed");
            throw SimpleBLE::Exception::OperationFailed("Disconnection attempt was not acknowledged.");
        }
    }
}

bool PeripheralWindows::is_connected() {
    BluetoothLEDevice device = nullptr;
    {
        std::lock_guard<std::mutex> lock(disconnection_mutex_);
        device = device_;
    }
    if (device == nullptr) return false;

    if (SimpleBLE::Config::WinRT::use_deferred_disconnect) {
        if (connection_state_ == ConnectionState::Disconnecting ||
            connection_state_ == ConnectionState::Disconnected) {
            return false;
        }
    }

    return MtaManager::get().execute_sync<bool>(
        [device]() { return device.ConnectionStatus() == BluetoothConnectionStatus::Connected; });
}

bool PeripheralWindows::is_connectable() { return connectable_; }

bool PeripheralWindows::is_paired() { throw Exception::OperationNotSupported(); }

void PeripheralWindows::unpair() { throw Exception::OperationNotSupported(); }

BondRenewalResult PeripheralWindows::renew_bond(bool require_authenticated, bool resume,
                                                std::chrono::steady_clock::time_point window_deadline) {
    using namespace winrt::Windows::Devices::Enumeration;
    const auto renewal_lifetime = shared_from_this();
    (void)renewal_lifetime;
    ConnectionOperation operation(connect_or_renew_active_);
    if (!operation) return BondRenewalResult::Refused;
    const auto failure = [this]() {
        return bond_renewal_pending_ ? BondRenewalResult::Pending : BondRenewalResult::Refused;
    };
    if (resume != bond_renewal_pending_ || require_authenticated) return failure();

    try {
        return MtaManager::get().execute_on_separate_mta<BondRenewalResult>([this, resume, window_deadline, failure]() {
            if (bond_operation_ && bond_operation_.Status() == Foundation::AsyncStatus::Started) {
                return failure();
            }
            bond_operation_ = nullptr;

            BluetoothLEDevice device = nullptr;
            uint64_t generation = 0;
            {
                std::lock_guard<std::mutex> lock(disconnection_mutex_);
                device = device_;
                generation = connection_generation_;
            }
            const auto address = _str_to_mac_address(address_);
            if (!device) {
                device = async_get_for(BluetoothLEDevice::FromBluetoothAddressAsync(address),
                                       kConnectOperationTimeoutMs);
            }
            if (!device || device.BluetoothAddress() != address) return failure();

            const auto pairing = device.DeviceInformation().Pairing();
            static constexpr auto protection = DevicePairingProtectionLevel::Encryption;
            const auto has_encryption = [](DevicePairingProtectionLevel used) {
                return used == protection || used == DevicePairingProtectionLevel::EncryptionAndAuthentication;
            };
            const bool paired = pairing.IsPaired();
            if (resume && paired) {
                // Windows may have completed the earlier operation or the
                // user may have paired in Settings. Verify before retrying GATT.
                if (!has_encryption(pairing.ProtectionLevel())) return failure();
                bond_renewal_pending_ = false;
                return BondRenewalResult::Completed;
            }
            if (resume && !pairing.CanPair()) return failure();
            if (!resume && !can_replace_bond(false, paired, paired && pairing.ProtectionLevel() == protection)) {
                return failure();
            }

            // Register the desktop-supported ceremony before touching the
            // existing bond. Windows owns the system consent dialog.
            const auto custom = pairing.Custom();
            if (!custom) return failure();
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(TEN_SECONDS_IN_MSECS + kBondPairingTimeoutMs);
            auto accepting = std::make_shared<std::atomic<bool>>(false);
            const auto token = custom.PairingRequested(
                [accepting, deadline](const DeviceInformationCustomPairing&,
                                      const DevicePairingRequestedEventArgs& args) {
                    if (accepting->load() && std::chrono::steady_clock::now() < deadline &&
                        args.PairingKind() == DevicePairingKinds::ConfirmOnly) {
                        args.Accept();
                    }
                });
            struct PairingRegistration {
                const DeviceInformationCustomPairing& custom;
                const winrt::event_token token;
                std::atomic<bool>& accepting;
                ~PairingRegistration() {
                    accepting.store(false);
                    try {
                        custom.PairingRequested(token);
                    } catch (...) {
                    }
                }
            } registration{custom, token, *accepting};

            if (std::chrono::steady_clock::now() >= window_deadline) return failure();
            MtaManager::get().execute_sync([this, device, generation]() {
                _finalize_connection_locked_mta(device, generation, false);
                device.Close();
            });
            return replace_bond(
                bond_renewal_pending_, resume, [&]() { return pairing.UnpairAsync(); },
                [&](const auto& operation) {
                    bond_operation_ = operation.template as<Foundation::IAsyncInfo>();
                    const auto removed = async_get_for(operation, TEN_SECONDS_IN_MSECS).Status();
                    return removed == DeviceUnpairingResultStatus::Unpaired ||
                           removed == DeviceUnpairingResultStatus::AlreadyUnpaired;
                },
                [&]() {
                    if (resume && std::chrono::steady_clock::now() >= window_deadline) return false;
                    accepting->store(true);
                    const auto operation = custom.PairAsync(DevicePairingKinds::ConfirmOnly, protection);
                    bond_operation_ = operation.as<Foundation::IAsyncInfo>();
                    const auto paired_result = async_get_for(operation, kBondPairingTimeoutMs);
                    return (paired_result.Status() == DevicePairingResultStatus::Paired ||
                            paired_result.Status() == DevicePairingResultStatus::AlreadyPaired) &&
                           has_encryption(paired_result.ProtectionLevelUsed());
                },
                window_deadline);
        });
    } catch (...) {
        return failure();
    }
}

BondRenewalResult PeripheralWindows::pair_with_passkey(uint32_t passkey, std::chrono::steady_clock::time_point deadline) {
    using namespace winrt::Windows::Devices::Enumeration;
    if (passkey > 999999 || std::chrono::steady_clock::now() >= deadline) return BondRenewalResult::Refused;
    const auto self = shared_from_this();
    ConnectionOperation operation(connect_or_renew_active_);
    if (!operation || bond_renewal_pending_) return BondRenewalResult::Refused;

    try {
        return MtaManager::get().execute_on_separate_mta<BondRenewalResult>([this, self, passkey, deadline]() {
            if (bond_operation_ && bond_operation_.Status() == Foundation::AsyncStatus::Started) return BondRenewalResult::Refused;
            bond_operation_ = nullptr;
            BluetoothLEDevice device = nullptr;
            uint64_t generation = 0;
            {
                std::lock_guard<std::mutex> lock(disconnection_mutex_);
                device = device_;
                generation = connection_generation_;
            }
            if (!device) return BondRenewalResult::Refused;
            const auto on_candidate = [self, device, generation]() {
                std::lock_guard<std::mutex> lock(self->disconnection_mutex_);
                return self->connection_generation_ == generation && self->device_ == device &&
                       device.ConnectionStatus() == BluetoothConnectionStatus::Connected;
            };
            if (!on_candidate()) return BondRenewalResult::Refused;
            const auto info = device.DeviceInformation();
            const auto pairing = info.Pairing();
            if (pairing.IsPaired()) {
                // The caller authenticated this candidate on the existing
                // link. Remove only this WinRT device's stale registration.
                // Unpair disconnects the link; a fresh verification is
                // required before this API can use a new PIN.
                if (!on_candidate() || std::chrono::steady_clock::now() >= deadline)
                    return BondRenewalResult::Refused;
                const auto unpair = pairing.UnpairAsync();
                bond_operation_ = unpair.as<Foundation::IAsyncInfo>();
                const auto status = async_get_for(unpair, TEN_SECONDS_IN_MSECS).Status();
                return status == DeviceUnpairingResultStatus::Unpaired ||
                               status == DeviceUnpairingResultStatus::AlreadyUnpaired
                           ? BondRenewalResult::Pending : BondRenewalResult::Refused;
            }
            if (!pairing.CanPair()) return BondRenewalResult::Refused;
            const auto custom = pairing.Custom();
            if (!custom) return BondRenewalResult::Refused;

            // The event revoker and the exchange both expire this PIN. A
            // parallel callback, a different ceremony or a replacement link
            // cannot reuse it.
            auto pin = std::make_shared<std::atomic<uint32_t>>(passkey);
            auto submitted = std::make_shared<std::atomic<bool>>(false);
            static constexpr uint32_t spent = UINT32_MAX;
            const auto registration = custom.PairingRequested(winrt::auto_revoke,
                [pin, submitted, deadline, target = info.Id(), on_candidate](
                    const DeviceInformationCustomPairing&, const DevicePairingRequestedEventArgs& args) {
                    if (args.PairingKind() != DevicePairingKinds::ProvidePin ||
                        args.DeviceInformation().Id() != target ||
                        std::chrono::steady_clock::now() >= deadline || !on_candidate()) return;
                    uint32_t value = pin->exchange(spent);
                    if (value == spent) return;
                    std::array<wchar_t, 6> digits{};
                    for (auto digit = digits.rbegin(); digit != digits.rend(); ++digit) {
                        *digit = static_cast<wchar_t>(L'0' + value % 10);
                        value /= 10;
                    }
                    args.Accept(winrt::hstring{std::wstring_view{digits.data(), digits.size()}});
                    submitted->store(true);
                });
            struct ExpirePin {
                std::atomic<uint32_t>& pin;
                ~ExpirePin() { pin.store(UINT32_MAX); }
            } expire{*pin};

            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0 || !on_candidate()) return BondRenewalResult::Refused;
            constexpr auto protection = DevicePairingProtectionLevel::EncryptionAndAuthentication;
            const auto pair_operation = custom.PairAsync(DevicePairingKinds::ProvidePin, protection);
            bond_operation_ = pair_operation.as<Foundation::IAsyncInfo>();
            const auto timeout = static_cast<uint32_t>(std::min<int64_t>(remaining, kBondPairingTimeoutMs));
            const auto result = async_get_for(pair_operation, timeout);
            return submitted->load() && std::chrono::steady_clock::now() < deadline &&
                   on_candidate() && result.Status() == DevicePairingResultStatus::Paired &&
                   result.ProtectionLevelUsed() == protection
                       ? BondRenewalResult::Completed : BondRenewalResult::Refused;
        });
    } catch (...) {
        return BondRenewalResult::Refused;
    }
}

SharedPtrVector<ServiceBase> PeripheralWindows::available_services() {
    return MtaManager::get().execute_sync<SharedPtrVector<ServiceBase>>([this]() {
        SharedPtrVector<ServiceBase> service_list;
        for (auto& [service_uuid, service] : gatt_map_) {
            // Build the list of characteristics for the service.
            SharedPtrVector<CharacteristicBase> characteristic_list;
            for (auto& [characteristic_uuid, characteristic] : service.characteristics) {
                // Build the list of descriptors for the characteristic.
                SharedPtrVector<DescriptorBase> descriptor_list;
                for (auto& [descriptor_uuid, descriptor] : characteristic.descriptors) {
                    descriptor_list.push_back(std::make_shared<DescriptorBase>(descriptor_uuid));
                }

                uint32_t properties = (uint32_t)characteristic.obj.CharacteristicProperties();

                bool can_read = (properties & (uint32_t)GattCharacteristicProperties::Read) != 0;
                bool can_write_request = (properties & (uint32_t)GattCharacteristicProperties::Write) != 0;
                bool can_write_command = (properties & (uint32_t)GattCharacteristicProperties::WriteWithoutResponse) !=
                                         0;
                bool can_notify = (properties & (uint32_t)GattCharacteristicProperties::Notify) != 0;
                bool can_indicate = (properties & (uint32_t)GattCharacteristicProperties::Indicate) != 0;

                characteristic_list.push_back(std::make_shared<CharacteristicBase>(
                    characteristic_uuid, descriptor_list, can_read, can_write_request, can_write_command, can_notify,
                    can_indicate));
            }
            service_list.push_back(std::make_shared<ServiceBase>(service_uuid, characteristic_list));
        }
        return service_list;
    });
}

SharedPtrVector<ServiceBase> PeripheralWindows::advertised_services() {
    SharedPtrVector<ServiceBase> service_list;
    for (auto& [service_uuid, data] : service_data_) {
        service_list.push_back(std::make_shared<ServiceBase>(service_uuid, data));
    }

    return service_list;
}

std::map<uint16_t, ByteArray> PeripheralWindows::manufacturer_data() { return manufacturer_data_; }

ByteArray PeripheralWindows::read(BluetoothUUID const& service, BluetoothUUID const& characteristic) {
    return MtaManager::get().execute_sync<ByteArray>([this, service, characteristic]() {
        GattCharacteristic gatt_characteristic = _fetch_characteristic(service, characteristic).obj;
        // Validate that the operation can be performed.
        uint32_t gatt_characteristic_prop = (uint32_t)gatt_characteristic.CharacteristicProperties();
        if ((gatt_characteristic_prop & (uint32_t)GattCharacteristicProperties::Read) == 0) {
            throw SimpleBLE::Exception::OperationNotSupported("read", guid_to_uuid(gatt_characteristic.Uuid()));
        }

        // Read the value.
        auto result = async_get(gatt_characteristic.ReadValueAsync(Devices::Bluetooth::BluetoothCacheMode::Uncached));
        if (result.Status() != GenericAttributeProfile::GattCommunicationStatus::Success) {
            throw SimpleBLE::Exception::OperationFailed();
        }
        return ibuffer_to_bytearray(result.Value());
    });
}

void PeripheralWindows::write_request(BluetoothUUID const& service, BluetoothUUID const& characteristic,
                                      ByteArray const& data) {
    MtaManager::get().execute_sync([this, service, characteristic, &data]() {
        GattCharacteristic gatt_characteristic = _fetch_characteristic(service, characteristic).obj;
        // Validate that the operation can be performed.
        uint32_t gatt_characteristic_prop = (uint32_t)gatt_characteristic.CharacteristicProperties();
        if ((gatt_characteristic_prop & (uint32_t)GattCharacteristicProperties::Write) == 0) {
            throw SimpleBLE::Exception::OperationNotSupported("write_request", guid_to_uuid(gatt_characteristic.Uuid()));
        }

        // Convert the request data to a buffer.
        winrt::Windows::Storage::Streams::IBuffer buffer = bytearray_to_ibuffer(data);

        // Write the value.
        auto result = async_get(gatt_characteristic.WriteValueAsync(buffer, GattWriteOption::WriteWithResponse));
        if (result != GenericAttributeProfile::GattCommunicationStatus::Success) {
            throw SimpleBLE::Exception::OperationFailed();
        }
    });
}

void PeripheralWindows::write_command(BluetoothUUID const& service, BluetoothUUID const& characteristic,
                                      ByteArray const& data) {
    MtaManager::get().execute_sync([this, service, characteristic, &data]() {
        GattCharacteristic gatt_characteristic = _fetch_characteristic(service, characteristic).obj;
        // Validate that the operation can be performed.
        uint32_t gatt_characteristic_prop = (uint32_t)gatt_characteristic.CharacteristicProperties();
        if ((gatt_characteristic_prop & (uint32_t)GattCharacteristicProperties::WriteWithoutResponse) == 0) {
            throw SimpleBLE::Exception::OperationNotSupported("write_command", guid_to_uuid(gatt_characteristic.Uuid()));
        }

        // Convert the request data to a buffer.
        winrt::Windows::Storage::Streams::IBuffer buffer = bytearray_to_ibuffer(data);

        // Write the value.
        auto result = async_get(gatt_characteristic.WriteValueAsync(buffer, GattWriteOption::WriteWithoutResponse));
        if (result != GenericAttributeProfile::GattCommunicationStatus::Success) {
            throw SimpleBLE::Exception::OperationFailed();
        }
    });
}

void PeripheralWindows::notify(BluetoothUUID const& service, BluetoothUUID const& characteristic,
                               std::function<void(ByteArray payload)> callback) {
    _subscribe(service, characteristic, std::move(callback), GattCharacteristicProperties::Notify,
               GattClientCharacteristicConfigurationDescriptorValue::Notify);
}

void PeripheralWindows::indicate(BluetoothUUID const& service, BluetoothUUID const& characteristic,
                                 std::function<void(ByteArray payload)> callback) {
    _subscribe(service, characteristic, std::move(callback), GattCharacteristicProperties::Indicate,
               GattClientCharacteristicConfigurationDescriptorValue::Indicate);
}

void PeripheralWindows::unsubscribe(BluetoothUUID const& service, BluetoothUUID const& characteristic) {
    MtaManager::get().execute_sync([this, service, characteristic]() {
        gatt_characteristic_t& gatt_characteristic_holder = _fetch_characteristic(service, characteristic);
        GattCharacteristic gatt_characteristic = gatt_characteristic_holder.obj;
        if (gatt_characteristic_holder.value_changed_token) {
            // Unregister the callback.
            gatt_characteristic.ValueChanged(gatt_characteristic_holder.value_changed_token);
            gatt_characteristic_holder.value_changed_token = {0};
        }

        // Start the indication.
        auto result = async_get(gatt_characteristic.WriteClientCharacteristicConfigurationDescriptorWithResultAsync(
            GattClientCharacteristicConfigurationDescriptorValue::None));

        if (result.Status() != GenericAttributeProfile::GattCommunicationStatus::Success) {
            throw SimpleBLE::Exception::OperationFailed();
        }
    });
}

ByteArray PeripheralWindows::read(BluetoothUUID const& service, BluetoothUUID const& characteristic,
                                  BluetoothUUID const& descriptor) {
    return MtaManager::get().execute_sync<ByteArray>([this, service, characteristic, descriptor]() {
        GattDescriptor gatt_descriptor = _fetch_descriptor(service, characteristic, descriptor);
        // Read the value.
        auto result = async_get(gatt_descriptor.ReadValueAsync(Devices::Bluetooth::BluetoothCacheMode::Uncached));
        if (result.Status() != GenericAttributeProfile::GattCommunicationStatus::Success) {
            throw SimpleBLE::Exception::OperationFailed();
        }
        return ibuffer_to_bytearray(result.Value());
    });
}

void PeripheralWindows::write(BluetoothUUID const& service, BluetoothUUID const& characteristic,
                              BluetoothUUID const& descriptor, ByteArray const& data) {
    MtaManager::get().execute_sync([this, service, characteristic, descriptor, &data]() {
        GattDescriptor gatt_descriptor = _fetch_descriptor(service, characteristic, descriptor);
        // Convert the request data to a buffer.
        winrt::Windows::Storage::Streams::IBuffer buffer = bytearray_to_ibuffer(data);

        // Write the value.
        auto result = async_get(gatt_descriptor.WriteValueWithResultAsync(buffer));
        if (result.Status() != GenericAttributeProfile::GattCommunicationStatus::Success) {
            throw SimpleBLE::Exception::OperationFailed();
        }
    });
}

void PeripheralWindows::set_callback_on_connected(std::function<void()> on_connected) {
    if (on_connected) {
        callback_on_connected_.load(std::move(on_connected));
    } else {
        callback_on_connected_.unload();
    }
}

void PeripheralWindows::set_callback_on_disconnected(std::function<void()> on_disconnected) {
    if (on_disconnected) {
        callback_on_disconnected_.load(std::move(on_disconnected));
    } else {
        callback_on_disconnected_.unload();
    }
}

// Private methods

void PeripheralWindows::_subscribe(BluetoothUUID const& service, BluetoothUUID const& characteristic,
                                   std::function<void(ByteArray payload)> callback,
                                   GattCharacteristicProperties property,
                                   GattClientCharacteristicConfigurationDescriptorValue descriptor_value) {
    MtaManager::get().execute_sync([this, service, characteristic, callback, property, descriptor_value]() {
        gatt_characteristic_t& gatt_characteristic_holder = _fetch_characteristic(service, characteristic);
        GattCharacteristic gatt_characteristic = gatt_characteristic_holder.obj;
        // Validate that the operation can be performed.
        uint32_t gatt_characteristic_prop = (uint32_t)gatt_characteristic.CharacteristicProperties();
        if ((gatt_characteristic_prop & (uint32_t)property) == 0) {
            std::string operation = (property == GattCharacteristicProperties::Notify) ? "notify" : "indicate";
            throw SimpleBLE::Exception::OperationNotSupported(operation, guid_to_uuid(gatt_characteristic.Uuid()));
        }

        // If a notification for the given characteristic is already in progress, swap the callbacks.
        if (gatt_characteristic_holder.value_changed_token) {
            SIMPLEBLE_LOG_WARN("A notification for the given characteristic is already in progress. Swapping callbacks.");
            // Unregister the callback.
            gatt_characteristic.ValueChanged(gatt_characteristic_holder.value_changed_token);
            gatt_characteristic_holder.value_changed_token = {0};
        }

        gatt_characteristic_holder.value_changed_callback = [=](const GattCharacteristic& sender,
                                                                const GattValueChangedEventArgs& args) {
            // Convert the payload to a ByteArray.
            ByteArray payload = ibuffer_to_bytearray(args.CharacteristicValue());
            callback(payload);
        };

        // Register the callback.
        gatt_characteristic_holder.value_changed_token = gatt_characteristic.ValueChanged(
            gatt_characteristic_holder.value_changed_callback);

        // Start the notification.
        auto result = async_get(
            gatt_characteristic.WriteClientCharacteristicConfigurationDescriptorWithResultAsync(descriptor_value));

        if (result.Status() != GenericAttributeProfile::GattCommunicationStatus::Success) {
            if (gatt_requires_link_security(result)) throw Exception::LinkSecurityFailure();
            throw SimpleBLE::Exception::OperationFailed();
        }
    });
}

bool PeripheralWindows::_attempt_connect(bool use_cached, uint32_t timeout_ms, bool& link_security_failure) {
    const BluetoothCacheMode cache_mode =
        use_cached ? BluetoothCacheMode::Cached : BluetoothCacheMode::Uncached;

    // Convert any WinRT exception into a `return false` with a WARN log so the
    // retry loop in connect() can escalate (and so we can see exactly what's
    // failing in the user's logs, which otherwise just show the final
    // "GATT service discovery failed after all retries" message).
    try {
        return MtaManager::get().execute_sync<bool>([this, cache_mode, use_cached, timeout_ms, &link_security_failure]() {
            gatt_map_.clear();
            if (device_ == nullptr) {
                SIMPLEBLE_LOG_WARN(fmt::format("[{}] _attempt_connect: device_ is null", address_));
                return false;
            }
            // We need to cache all services, characteristics and descriptors in the class, else
            // the underlying objects will be garbage collected.
            auto services_result = async_get_for(device_.GetGattServicesAsync(cache_mode), timeout_ms);
            if (services_result.Status() != GattCommunicationStatus::Success) {
                link_security_failure = gatt_requires_link_security(services_result);
                SIMPLEBLE_LOG_WARN(fmt::format("[{}] GetGattServicesAsync failed (cached={}): status={}", address_,
                                               use_cached, static_cast<int>(services_result.Status())));
                return false;
            }
            if (services_result.Services().Size() == 0) {
                SIMPLEBLE_LOG_WARN(
                    fmt::format("[{}] GetGattServicesAsync returned 0 services (cached={})", address_, use_cached));
                return false;
            }

            auto gatt_services = services_result.Services();
            for (GattDeviceService&& service : gatt_services) {
                // For each service...
                gatt_service_t gatt_service;
                gatt_service.obj = service;

                // Save the MTU size
                mtu_ = service.Session().MaxPduSize();

                // Request that Windows keep the GATT session active even when no
                // operations are in progress. Without this, Windows can let the
                // session go idle, which triggers a connection-parameter
                // renegotiation that degrades the notify rate.
                try {
                    service.Session().MaintainConnection(true);
                } catch (...) {
                }

                // Fetch the service UUID
                std::string service_uuid = guid_to_uuid(service.Uuid());

                // Fetch the service characteristics (same cache mode as the
                // services fetch for consistency; without this a Cached services
                // fetch but Uncached characteristics fetch can re-fail mid-way).
                auto characteristics_result = async_get_for(service.GetCharacteristicsAsync(cache_mode), timeout_ms);
                if (characteristics_result.Status() != GattCommunicationStatus::Success) {
                    link_security_failure = gatt_requires_link_security(characteristics_result);
                    SIMPLEBLE_LOG_WARN(
                        fmt::format("[{}] GetCharacteristicsAsync failed (cached={}, service={}): status={}", address_,
                                    use_cached, service_uuid, static_cast<int>(characteristics_result.Status())));
                    return false;
                }

                // Load the characteristics into the service
                auto gatt_characteristics = characteristics_result.Characteristics();
                for (GattCharacteristic&& characteristic : gatt_characteristics) {
                    // For each characteristic...
                    gatt_characteristic_t gatt_characteristic;
                    gatt_characteristic.obj = characteristic;

                    // Fetch the characteristic UUID
                    std::string characteristic_uuid = guid_to_uuid(characteristic.Uuid());

                    // Fetch the characteristic descriptors (same cache mode).
                    auto descriptors_result = async_get_for(characteristic.GetDescriptorsAsync(cache_mode), timeout_ms);
                    if (descriptors_result.Status() != GattCommunicationStatus::Success) {
                        link_security_failure = gatt_requires_link_security(descriptors_result);
                        SIMPLEBLE_LOG_WARN(fmt::format(
                            "[{}] GetDescriptorsAsync failed (cached={}, char={}): status={}", address_, use_cached,
                            characteristic_uuid, static_cast<int>(descriptors_result.Status())));
                        return false;
                    }

                    // Load the descriptors into the characteristic
                    auto gatt_descriptors = descriptors_result.Descriptors();
                    for (GattDescriptor&& descriptor : gatt_descriptors) {
                        // For each descriptor...
                        gatt_descriptor_t gatt_descriptor;
                        gatt_descriptor.obj = descriptor;

                        // Fetch the descriptor UUID.
                        std::string descriptor_uuid = guid_to_uuid(descriptor.Uuid());

                        // Append the descriptor to the characteristic.
                        gatt_characteristic.descriptors.emplace(descriptor_uuid, std::move(gatt_descriptor));
                    }

                    // Append the characteristic to the service.
                    gatt_service.characteristics.emplace(characteristic_uuid, std::move(gatt_characteristic));
                }

                // Append the service to the map.
                gatt_map_.emplace(service_uuid, std::move(gatt_service));
            }

            return true;
        });
    } catch (const SimpleBLE::Exception::WinRTException& e) {
        SIMPLEBLE_LOG_WARN(
            fmt::format("[{}] _attempt_connect WinRT exception (cached={}): {}",
                        address_, use_cached, e.what()));
        return false;
    } catch (const std::exception& e) {
        SIMPLEBLE_LOG_WARN(
            fmt::format("[{}] _attempt_connect std::exception (cached={}): {}",
                        address_, use_cached, e.what()));
        return false;
    } catch (...) {
        SIMPLEBLE_LOG_WARN(
            fmt::format("[{}] _attempt_connect unknown exception (cached={})",
                        address_, use_cached));
        return false;
    }
}

void PeripheralWindows::_reapply_preferred_connection_parameters_locked_mta() {
    BluetoothLEDevice device = nullptr;
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(disconnection_mutex_);
        if (device_ == nullptr) return;
        const auto now = std::chrono::steady_clock::now();
        if (last_connection_parameter_request_.time_since_epoch() !=
                std::chrono::steady_clock::duration::zero() &&
            now - last_connection_parameter_request_ <
                std::chrono::milliseconds(kConnectionParameterRetryCooldownMs)) {
            return;
        }
        last_connection_parameter_request_ = now;
        device = device_;
        generation = connection_generation_;
    }
    try {
        // Request outside the state lock because Windows may raise a
        // synchronous event. Keep the request only for the same generation.
        auto request = device.RequestPreferredConnectionParameters(
            BluetoothLEPreferredConnectionParameters::ThroughputOptimized());
        BluetoothLEPreferredConnectionParametersRequest previous_request{nullptr};
        {
            std::lock_guard<std::mutex> lock(disconnection_mutex_);
            if (generation == connection_generation_ && device_ != nullptr) {
                previous_request = std::move(preferred_connection_params_request_);
                preferred_connection_params_request_ = std::move(request);
            }
        }
        // Release the previous WinRT request after leaving the state lock.
    } catch (...) {
        // A rejected preference must not fail an otherwise usable connection.
    }
}

void PeripheralWindows::_finalize_connection_locked_mta(const BluetoothLEDevice& event_device,
                                                        uint64_t expected_generation, bool notify_disconnected) {
    BluetoothLEDevice detached_device = nullptr;
    winrt::event_token detached_token{};
    winrt::event_token detached_parameters_token{};
    BluetoothLEPreferredConnectionParametersRequest detached_request{nullptr};
    std::map<BluetoothUUID, gatt_service_t> detached_services;

    {
        std::lock_guard<std::mutex> lock(disconnection_mutex_);
        if (expected_generation != connection_generation_) return;
        if (event_device != nullptr &&
            (device_ == nullptr || winrt::get_abi(device_) != winrt::get_abi(event_device))) {
            return;
        }

        detached_device = device_;
        detached_token = connection_status_changed_token_;
        connection_status_changed_token_ = {};
        detached_parameters_token = connection_params_changed_token_;
        connection_params_changed_token_ = {};
        detached_request = std::move(preferred_connection_params_request_);
        last_connection_parameter_request_ = {};
        detached_services.swap(gatt_map_);
        device_ = nullptr;
        ++connection_generation_;
        connection_state_ = ConnectionState::Disconnected;
    }

    // Revoke the callback before releasing any object that can provoke more
    // WinRT events. A duplicate event observes the incremented generation and
    // becomes a no-op.
    if (detached_device != nullptr && detached_token) {
        try {
            detached_device.ConnectionStatusChanged(detached_token);
        } catch (...) {
        }
    }
    if (detached_device != nullptr && detached_parameters_token) {
        try {
            detached_device.ConnectionParametersChanged(detached_parameters_token);
        } catch (...) {
        }
    }
    detached_request = nullptr;
    for (auto& [uuid, service] : detached_services) {
        if (service.obj) {
            try {
                service.obj.Close();
            } catch (...) {
            }
        }
    }

    disconnection_cv_.notify_all();
    if (notify_disconnected) {
        SAFE_CALLBACK_CALL(callback_on_disconnected_);
    }
}

// ──────────────────────────────────────────────────────────────────────────

gatt_characteristic_t& PeripheralWindows::_fetch_characteristic(const BluetoothUUID& service_uuid,
                                                                const BluetoothUUID& characteristic_uuid) {
    if (gatt_map_.count(service_uuid) == 0) {
        throw SimpleBLE::Exception::ServiceNotFound(service_uuid);
    }

    if (gatt_map_[service_uuid].characteristics.count(characteristic_uuid) == 0) {
        throw SimpleBLE::Exception::CharacteristicNotFound(characteristic_uuid);
    }

    return gatt_map_[service_uuid].characteristics.at(characteristic_uuid);
}

GattDescriptor PeripheralWindows::_fetch_descriptor(const BluetoothUUID& service_uuid,
                                                    const BluetoothUUID& characteristic_uuid,
                                                    const BluetoothUUID& descriptor_uuid) {
    if (gatt_map_.count(service_uuid) == 0) {
        throw SimpleBLE::Exception::ServiceNotFound(service_uuid);
    }

    if (gatt_map_[service_uuid].characteristics.count(characteristic_uuid) == 0) {
        throw SimpleBLE::Exception::CharacteristicNotFound(characteristic_uuid);
    }

    if (gatt_map_[service_uuid].characteristics[characteristic_uuid].descriptors.count(descriptor_uuid) == 0) {
        throw SimpleBLE::Exception::DescriptorNotFound(descriptor_uuid);
    }

    return gatt_map_[service_uuid].characteristics[characteristic_uuid].descriptors.at(descriptor_uuid).obj;
}
