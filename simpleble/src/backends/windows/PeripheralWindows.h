#pragma once

#include <simpleble/Exceptions.h>
#include <simpleble/Service.h>
#include <simpleble/Types.h>

#include "AdapterBaseTypes.h"
#include "PeripheralBase.h"

#include <kvn_safe_callback.hpp>

#include "winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h"
#include "winrt/Windows.Devices.Bluetooth.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>

using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;

namespace SimpleBLE {

struct gatt_descriptor_t {
    GattDescriptor obj = nullptr;
};

struct gatt_characteristic_t {
    GattCharacteristic obj = nullptr;
    winrt::event_token value_changed_token;
    std::function<void(const GattCharacteristic& sender, const GattValueChangedEventArgs& args)> value_changed_callback;
    std::map<BluetoothUUID, gatt_descriptor_t> descriptors;
};

struct gatt_service_t {
    GattDeviceService obj = nullptr;
    std::map<BluetoothUUID, gatt_characteristic_t> characteristics;
};

class PeripheralWindows : public PeripheralBase, public std::enable_shared_from_this<PeripheralWindows> {
  public:
    PeripheralWindows(BluetoothLEDevice device);
    PeripheralWindows(advertising_data_t advertising_data);
    virtual ~PeripheralWindows();

    virtual void* underlying() const override;

    virtual std::string identifier() override;
    virtual BluetoothAddress address() override;
    virtual SimpleBLE::BluetoothAddressType address_type() override;
    virtual int16_t rssi() override;
    virtual int16_t tx_power() override;
    virtual uint16_t mtu() override;

    virtual void connect() override;
    virtual void disconnect() override;
    virtual bool is_connected() override;
    virtual bool is_connectable() override;
    virtual bool is_paired() override;
    virtual void unpair() override;
    BondRenewalResult renew_bond(bool require_authenticated, bool resume,
                                 std::chrono::steady_clock::time_point window_deadline) override;
    BondRenewalResult pair_with_passkey(uint32_t passkey, std::chrono::steady_clock::time_point deadline) override;

    virtual std::vector<std::shared_ptr<ServiceBase>> available_services() override;
    virtual std::vector<std::shared_ptr<ServiceBase>> advertised_services() override;
    virtual std::map<uint16_t, ByteArray> manufacturer_data() override;

    // clang-format off
    virtual ByteArray read(BluetoothUUID const& service, BluetoothUUID const& characteristic) override;
    virtual void write_request(BluetoothUUID const& service, BluetoothUUID const& characteristic, ByteArray const& data) override;
    virtual void write_command(BluetoothUUID const& service, BluetoothUUID const& characteristic, ByteArray const& data) override;
    virtual void notify(BluetoothUUID const& service, BluetoothUUID const& characteristic, std::function<void(ByteArray payload)> callback) override;
    virtual void indicate(BluetoothUUID const& service, BluetoothUUID const& characteristic, std::function<void(ByteArray payload)> callback) override;
    virtual void unsubscribe(BluetoothUUID const& service, BluetoothUUID const& characteristic) override;

    virtual ByteArray read(BluetoothUUID const& service, BluetoothUUID const& characteristic, BluetoothUUID const& descriptor) override;
    virtual void write(BluetoothUUID const& service, BluetoothUUID const& characteristic, BluetoothUUID const& descriptor, ByteArray const& data) override;
    // clang-format on

    virtual void set_callback_on_connected(std::function<void()> on_connected) override;
    virtual void set_callback_on_disconnected(std::function<void()> on_disconnected) override;

    // Internal methods not exposed to the user.

    void update_advertising_data(advertising_data_t advertising_data);
    bool is_disconnect_pending() const noexcept;

  private:
    BluetoothLEDevice device_{nullptr};
    // Keep GATT connect and bond renewal exclusive for this peripheral.
    // Renewal state belongs to the caller that reserved this peripheral.
    std::atomic<bool> connect_or_renew_active_{false};
    bool bond_renewal_pending_ = false;
    winrt::Windows::Foundation::IAsyncInfo bond_operation_{nullptr};

    // NOTE: Calling device_.Name() or device_.BluetoothAddress() might
    // cause a crash on some devices.
    // This is because any operation on the object before it is connected will
    // initiate a connection, which can then cause further cascading failures.
    // See:
    // https://docs.microsoft.com/en-us/uwp/api/windows.devices.bluetooth.bluetoothledevice.frombluetoothaddressasync

    std::string identifier_;
    BluetoothAddress address_;
    SimpleBLE::BluetoothAddressType address_type_;
    int16_t rssi_ = INT16_MIN;
    int16_t tx_power_ = INT16_MIN;
    uint16_t mtu_;
    bool connectable_;
    winrt::event_token connection_status_changed_token_;
    winrt::event_token connection_params_changed_token_;
    BluetoothLEPreferredConnectionParametersRequest preferred_connection_params_request_{nullptr};
    static constexpr int64_t kConnectionParameterRetryCooldownMs = 2000;
    std::chrono::steady_clock::time_point last_connection_parameter_request_{};

    // Serialized with connection cleanup. The cooldown prevents an OS
    // parameter event from feeding back into an endless request/event loop.
    void _reapply_preferred_connection_parameters_locked_mta();

    // Detach one connection generation and close its retained GATT services
    // exactly once. Event handlers and the destructor both use this path;
    // explicit disconnect only requests BluetoothLEDevice::Close and lets the
    // resulting event finalize state.
    void _finalize_connection_locked_mta(const BluetoothLEDevice& event_device, uint64_t expected_generation,
                                         bool notify_disconnected);

    // Internal state for deferred (non-blocking) disconnect mode
    // Only active when Config::WinRT::use_deferred_disconnect == true
    enum class ConnectionState { Disconnected, Connecting, Connected, Disconnecting };
    std::atomic<ConnectionState> connection_state_{ConnectionState::Disconnected};

    std::condition_variable disconnection_cv_;
    // Guards device_, connection_status_changed_token_ and generation
    // snapshots. gatt_map_ is transferred under this mutex and otherwise only
    // accessed inside MtaManager's serialized execution domain.
    std::mutex disconnection_mutex_;
    uint64_t connection_generation_{0};

    std::map<BluetoothUUID, gatt_service_t> gatt_map_;

    kvn::safe_callback<void()> callback_on_connected_;
    kvn::safe_callback<void()> callback_on_disconnected_;

    std::map<uint16_t, SimpleBLE::ByteArray> manufacturer_data_;
    std::map<BluetoothUUID, SimpleBLE::ByteArray> service_data_;

    // use_cached=true => pass BluetoothCacheMode::Cached to GetGattServicesAsync
    // etc. Paired devices have their service structure persisted by Windows, so
    // Cached mode often succeeds on reconnect where Uncached fails (observed
    // with certain third-party BLE dongles).
    bool _attempt_connect(bool use_cached, uint32_t timeout_ms, bool& link_security_failure);

    gatt_characteristic_t& _fetch_characteristic(const BluetoothUUID& service_uuid,
                                                 const BluetoothUUID& characteristic_uuid);

    GattDescriptor _fetch_descriptor(const BluetoothUUID& service_uuid, const BluetoothUUID& characteristic_uuid,
                                     const BluetoothUUID& descriptor_uuid);

    void _subscribe(BluetoothUUID const& service, BluetoothUUID const& characteristic,
                    std::function<void(ByteArray payload)> callback, GattCharacteristicProperties property,
                    GattClientCharacteristicConfigurationDescriptorValue descriptor_value);
};

}  // namespace SimpleBLE
