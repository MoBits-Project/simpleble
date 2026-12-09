#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <simplecble/export.h>

#include <simplecble/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Releases all memory and resources consumed by the specific
 *        instance of simpleble_peripheral_t.
 *
 * @param handle
 */
SIMPLECBLE_EXPORT void simpleble_peripheral_release_handle(simpleble_peripheral_t handle);

/**
 * @brief Returns the underlying OS object/handle.
 *
 * @param handle
 * @return void*
 */
SIMPLECBLE_EXPORT void* simpleble_peripheral_underlying(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @note The user is responsible for freeing the returned value by calling `simpleble_free`.
 *
 * @param handle
 * @return char*
 */
SIMPLECBLE_EXPORT char* simpleble_peripheral_identifier(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @note The user is responsible for freeing the returned value by calling `simpleble_free`.
 *
 * @param handle
 * @return char*
 */
SIMPLECBLE_EXPORT char* simpleble_peripheral_address(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @param handle
 * @return simpleble_address_type_t
 */
SIMPLECBLE_EXPORT simpleble_address_type_t simpleble_peripheral_address_type(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @param handle
 * @return int16_t
 */
SIMPLECBLE_EXPORT int16_t simpleble_peripheral_rssi(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @param handle
 * @return int16_t
 */
SIMPLECBLE_EXPORT int16_t simpleble_peripheral_tx_power(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @param handle
 * @return uint16_t
 */
SIMPLECBLE_EXPORT uint16_t simpleble_peripheral_mtu(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @param handle
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_connect(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @param handle
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_disconnect(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @param handle
 * @param connected
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_is_connected(simpleble_peripheral_t handle, bool* connected);

/**
 * @brief
 *
 * @param handle
 * @param connectable
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_is_connectable(simpleble_peripheral_t handle, bool* connectable);

/**
 * @brief
 *
 * @param handle
 * @param paired
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_is_paired(simpleble_peripheral_t handle, bool* paired);

/**
 * @brief
 *
 * @param handle
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_unpair(simpleble_peripheral_t handle);

/* Windows only. Replace an existing bond only if its protection can be
 * preserved. After SIMPLEBLE_BOND_RENEWAL_PENDING, resume the same operation
 * on this handle with resume=true, without deleting a bond again. */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_renew_bond(simpleble_peripheral_t handle,
                                                                  bool require_authenticated, bool resume);

/* Like renew_bond, but refuses to remove an existing bond once the remaining
 * validity of the device's pairing advertisement has elapsed. */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_renew_bond_with_window(simpleble_peripheral_t handle,
                                                                              bool require_authenticated, bool resume,
                                                                              uint32_t window_remaining_ms);

/* Windows only. Uses the current candidate connection and authenticated
 * encryption. The six-digit PIN comes from the caller's authenticated
 * channel. remaining_ms is bounded to 1..60000. A result of
 * SIMPLEBLE_BOND_RENEWAL_PENDING means the targeted OS bond was removed
 * and the caller must establish a new authenticated candidate link. */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_pair_with_passkey(simpleble_peripheral_t handle,
                                                                        uint32_t passkey, uint32_t remaining_ms);

/**
 * @brief
 *
 * @param handle
 * @return size_t
 */
SIMPLECBLE_EXPORT size_t simpleble_peripheral_services_count(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @param handle
 * @param index
 * @param services
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_services_get(simpleble_peripheral_t handle, size_t index,
                                                                   simpleble_service_t* services);

/**
 * @brief
 *
 * @param handle
 * @return size_t
 */
SIMPLECBLE_EXPORT size_t simpleble_peripheral_manufacturer_data_count(simpleble_peripheral_t handle);

/**
 * @brief
 *
 * @param handle
 * @param index
 * @param manufacturer_data
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_manufacturer_data_get(
    simpleble_peripheral_t handle, size_t index, simpleble_manufacturer_data_t* manufacturer_data);

/**
 * @brief
 *
 * @note The user is responsible for freeing the pointer returned in data by calling `simpleble_free`.
 *
 * @param handle
 * @param service
 * @param characteristic
 * @param data
 * @param data_length
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_read(simpleble_peripheral_t handle, simpleble_uuid_t service,
                                                           simpleble_uuid_t characteristic, uint8_t** data,
                                                           size_t* data_length);

/**
 * @brief
 *
 * @param handle
 * @param service
 * @param characteristic
 * @param data
 * @param data_length
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_write_request(simpleble_peripheral_t handle,
                                                                    simpleble_uuid_t service,
                                                                    simpleble_uuid_t characteristic,
                                                                    const uint8_t* data, size_t data_length);

/**
 * @brief
 *
 * @param handle
 * @param service
 * @param characteristic
 * @param data
 * @param data_length
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_write_command(simpleble_peripheral_t handle,
                                                                    simpleble_uuid_t service,
                                                                    simpleble_uuid_t characteristic,
                                                                    const uint8_t* data, size_t data_length);

/**
 * @brief
 *
 * @param handle
 * @param service
 * @param characteristic
 * @param callback
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_notify(
    simpleble_peripheral_t handle, simpleble_uuid_t service, simpleble_uuid_t characteristic,
    void (*callback)(simpleble_peripheral_t handle, simpleble_uuid_t service, simpleble_uuid_t characteristic,
                     const uint8_t* data, size_t data_length, void* userdata),
    void* userdata);

/**
 * @brief
 *
 * @param handle
 * @param service
 * @param characteristic
 * @param callback
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_indicate(
    simpleble_peripheral_t handle, simpleble_uuid_t service, simpleble_uuid_t characteristic,
    void (*callback)(simpleble_peripheral_t handle, simpleble_uuid_t service, simpleble_uuid_t characteristic,
                     const uint8_t* data, size_t data_length, void* userdata),
    void* userdata);

/**
 * @brief
 *
 * @param handle
 * @param service
 * @param characteristic
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_unsubscribe(simpleble_peripheral_t handle,
                                                                  simpleble_uuid_t service,
                                                                  simpleble_uuid_t characteristic);

/**
 * @brief
 *
 * @note The user is responsible for freeing the pointer returned in data by calling `simpleble_free`.
 *
 * @param handle
 * @param service
 * @param characteristic
 * @param descriptor
 * @param data
 * @param data_length
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_read_descriptor(simpleble_peripheral_t handle,
                                                                      simpleble_uuid_t service,
                                                                      simpleble_uuid_t characteristic,
                                                                      simpleble_uuid_t descriptor, uint8_t** data,
                                                                      size_t* data_length);

/**
 * @brief
 *
 * @param handle
 * @param service
 * @param characteristic
 * @param descriptor
 * @param data
 * @param data_length
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_write_descriptor(simpleble_peripheral_t handle,
                                                                       simpleble_uuid_t service,
                                                                       simpleble_uuid_t characteristic,
                                                                       simpleble_uuid_t descriptor, const uint8_t* data,
                                                                       size_t data_length);

/**
 * @brief
 *
 * @param handle
 * @param callback
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_set_callback_on_connected(
    simpleble_peripheral_t handle, void (*callback)(simpleble_peripheral_t peripheral, void* userdata), void* userdata);

/**
 * @brief
 *
 * @param handle
 * @param callback
 * @return simpleble_err_t
 */
SIMPLECBLE_EXPORT simpleble_err_t simpleble_peripheral_set_callback_on_disconnected(
    simpleble_peripheral_t handle, void (*callback)(simpleble_peripheral_t peripheral, void* userdata), void* userdata);

#ifdef __cplusplus
}
#endif
