#import "PeripheralBaseMacOS.h"
#import "CharacteristicBase.h"
#import "CommonUtils.h"
#import "DescriptorBase.h"
#import "LoggingInternal.h"
#import "ServiceBase.h"
#import "Utils.h"

#import <simpleble/Characteristic.h>
#import <simpleble/Descriptor.h>
#import <simpleble/Exceptions.h>
#import <simpleble/Service.h>
#import <chrono>
#import <condition_variable>
#import <mutex>
#import <optional>
#import <string>

// On iOS a write without response is only handed to CoreBluetooth while
// canSendWriteWithoutResponse is YES. Otherwise it throws at once and nothing
// is written, now or later: CoreBluetooth would keep the payload and send it
// at an unknown later time, ahead of every command written after it. macOS
// keeps the previous unchecked write. Tests may set the macro explicitly.
#ifndef SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT
#if TARGET_OS_IOS
#define SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT 1
#else
#define SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT 0
#endif
#endif

// The deadline of a wait without a time limit.
static const auto kNoDeadline = std::chrono::steady_clock::time_point::max();

static std::chrono::steady_clock::time_point deadlineIn(std::chrono::milliseconds limit) {
    return std::chrono::steady_clock::now() + limit;
}

// --------------------------------------------------

// What a characteristic's or descriptor's operation waits for. A completion
// only ends an operation of its own kind.
typedef NS_ENUM(NSUInteger, BleOperation) {
    BleOperationOther = 0,  // Connection, discovery: one at a time, never abandoned to a later one.
    BleOperationRead,
    BleOperationWrite,
    BleOperationNotifyState,
    BleOperationCount,
};

// One pending operation. All of its state is read and written under
// @synchronized(peripheral object); the thread that waits holds
// @synchronized(task), so there is at most one waiter. The delegate only sets
// the state and signals: it never waits for the thread it wakes.
@interface BleTask : NSObject {
    std::mutex _mutex;
    std::condition_variable _changed;
    uint64_t _generation;  // Under _mutex. Every end of an operation adds one.
    NSUInteger _late[BleOperationCount];
    BleOperation _operation;
}
@property(strong, atomic) NSError* error;
@property(atomic) BOOL pending;
// The operation ended without its own completion: disconnected, or the services changed.
@property(atomic) BOOL cancelled;

- (void)begin:(BleOperation)operation;
- (void)complete:(BleOperation)operation error:(NSError*)error;
- (void)notified;
- (void)abandon;
- (void)cancel;
- (void)finish;

- (uint64_t)generation;
- (BOOL)waitPast:(uint64_t)generation until:(std::chrono::steady_clock::time_point)deadline;
@end

@implementation BleTask
- (instancetype)init {
    self = [super init];
    if (self) {
        _pending = NO;
    }
    return self;
}

- (void)begin:(BleOperation)operation {
    self.error = nil;
    self.cancelled = NO;
    _operation = operation;
    self.pending = YES;
}

// ATT answers the requests of a link in order, so the completion of a request
// whose wait was given up arrives before that of any later one: it is counted
// here and never taken for the later one's.
- (void)complete:(BleOperation)operation error:(NSError*)error {
    if (_late[operation] > 0) {
        _late[operation]--;
        return;
    }
    if (!self.pending || _operation != operation) return;
    self.error = error;
    [self finish];
}

// A notification: the answer to a read of a notifying characteristic.
- (void)notified {
    if (self.pending && _operation == BleOperationRead) [self finish];
}

// The wait timed out; the completion may still come.
- (void)abandon {
    _late[_operation]++;
    self.pending = NO;
}

// No completion of an earlier request comes after this.
- (void)cancel {
    for (NSUInteger& late : _late) late = 0;
    if (self.pending) self.cancelled = YES;
    [self finish];
}

- (void)finish {
    self.pending = NO;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _generation++;
    }
    _changed.notify_all();
}

- (uint64_t)generation {
    std::lock_guard<std::mutex> lock(_mutex);
    return _generation;
}

// NO once the deadline has passed without an end after `generation`.
- (BOOL)waitPast:(uint64_t)generation until:(std::chrono::steady_clock::time_point)deadline {
    std::unique_lock<std::mutex> lock(_mutex);
    const auto ended = [&] { return self->_generation != generation; };
    if (deadline == kNoDeadline) {
        _changed.wait(lock, ended);
        return YES;
    }
    return _changed.wait_until(lock, deadline, ended);
}
@end

@interface DescriptorExtras : NSObject
@property(strong) BleTask* task;
@end

@implementation DescriptorExtras
- (instancetype)init {
    self = [super init];
    if (self) {
        _task = [[BleTask alloc] init];
    }
    return self;
}
@end

@interface CharacteristicExtras : NSObject {
  @public
    std::function<void(SimpleBLE::ByteArray)> valueChangedCallback;
}
@property(strong) BleTask* task;
@property(strong) NSData* value;
@property(strong) NSMutableDictionary<NSString*, DescriptorExtras*>* descriptorExtras;
@end

@implementation CharacteristicExtras
- (instancetype)init {
    self = [super init];
    if (self) {
        _task = [[BleTask alloc] init];
        _descriptorExtras = [[NSMutableDictionary alloc] init];
    }
    return self;
}
@end

// --------------------------------------------------

@interface PeripheralBaseMacOS () {
}

@property(strong) CBPeripheral* peripheral;
@property(strong) CBCentralManager* centralManager;
@property(strong, atomic) BleTask* task;
@property(strong, atomic) NSError* disconnectionError;
@property(strong) NSMutableDictionary<NSString*, CharacteristicExtras*>* characteristicExtras;

- (CBService*)findService:(NSString*)uuid;
- (CBCharacteristic*)findCharacteristic:(NSString*)uuid service:(CBService*)service;
- (std::pair<CBService*, CBCharacteristic*>)findServiceAndCharacteristic:(NSString*)service_uuid
                                                     characteristic_uuid:(NSString*)characteristic_uuid;
- (void)throwBasedOnError:(NSError*)error withFormat:(NSString*)format, ...;
- (void)waitForTask:(BleTask*)task until:(std::chrono::steady_clock::time_point)deadline;
- (void)cancelPendingOperations;
- (NSError*)cancellationError;

@end

@implementation PeripheralBaseMacOS

- (instancetype)init:(CBPeripheral*)peripheral centralManager:(CBCentralManager*)centralManager {
    self = [super init];
    if (self) {
        // NOTE: It's important to make a copy of the peripheral and central objects into
        // a strong property to prevent them from being deallocated by ARC or the garbage collector.
        _peripheral = [peripheral copy];
        _centralManager = centralManager;

        _peripheral.delegate = self;
        _characteristicExtras = [[NSMutableDictionary alloc] init];
        _task = [[BleTask alloc] init];
    }
    return self;
}

- (void*)underlying {
    return (__bridge void*)self.peripheral;
}

- (NSString*)identifier {
    if (self.peripheral.name != nil) {
        return [self.peripheral.name copy];
    } else {
        return @"";
    }
}

- (NSString*)address {
    return [self.peripheral.identifier UUIDString];
}

- (uint16_t)mtu {
    return [self.peripheral maximumWriteValueLengthForType:CBCharacteristicWriteWithoutResponse];
}

- (void)connect {
    if (self.peripheral.state == CBPeripheralStateConnected) {
        return;
    }

    @synchronized(_task) {
        // --- Connect to the peripheral ---
        @synchronized(self) {
            [_task begin:BleOperationOther];
            [self.centralManager connectPeripheral:self.peripheral options:@{}];  // TODO: Do we need to pass any options?
        }

        [self waitForTask:_task until:deadlineIn(std::chrono::seconds(5))];

        if (self.peripheral.state != CBPeripheralStateConnected || _task.error != nil) {
            [self throwBasedOnError:_task.error withFormat:@"Peripheral Connection"];
        }

        // --- Discover services and characteristics ---

        @synchronized(self) {
            [_task begin:BleOperationOther];
            [self.peripheral discoverServices:nil];
        }

        [self waitForTask:_task until:kNoDeadline];

        if (self.peripheral.state != CBPeripheralStateConnected) {
            [self throwBasedOnError:_disconnectionError withFormat:@"Service Discovery"];
        }

        if (self.peripheral.services == nil || _task.error != nil) {
            [self throwBasedOnError:_task.error withFormat:@"Service Discovery"];
        }

        // For each service found, discover characteristics.
        for (CBService* service in self.peripheral.services) {
            @synchronized(self) {
                [_task begin:BleOperationOther];
                [self.peripheral discoverCharacteristics:nil forService:service];
            }

            [self waitForTask:_task until:kNoDeadline];

            if (self.peripheral.state != CBPeripheralStateConnected) {
                [self throwBasedOnError:_disconnectionError withFormat:@"Characteristic Discovery for service %@", service.UUID];
            }

            if (service.characteristics == nil || _task.error != nil) {
                [self throwBasedOnError:_task.error withFormat:@"Characteristic Discovery for service %@", service.UUID];
            }

            // For each characteristic, create the associated extra properties and discover descriptors.
            for (CBCharacteristic* characteristic in service.characteristics) {
                CharacteristicExtras* characteristicExtras = [[CharacteristicExtras alloc] init];

                @synchronized(self) {
                    [_task begin:BleOperationOther];
                    [self.peripheral discoverDescriptorsForCharacteristic:characteristic];
                }

                [self waitForTask:_task until:kNoDeadline];

                if (self.peripheral.state != CBPeripheralStateConnected) {
                    [self throwBasedOnError:_disconnectionError
                                 withFormat:@"Descriptor Discovery for characteristic %@", characteristic.UUID];
                }

                if (characteristic.descriptors == nil || _task.error != nil) {
                    [self throwBasedOnError:_task.error withFormat:@"Descriptor Discovery for characteristic %@", characteristic.UUID];
                }

                // For each descriptor, create the associated extra properties.
                for (CBDescriptor* descriptor in characteristic.descriptors) {
                    @synchronized(self) {
                        [characteristicExtras.descriptorExtras setObject:[[DescriptorExtras alloc] init]
                                                                  forKey:uuidToString(descriptor.UUID)];
                    }
                }

                @synchronized(self) {
                    [self.characteristicExtras setObject:characteristicExtras forKey:uuidToString(characteristic.UUID)];
                }
            }
        }
    }
}

- (void)disconnect {
    if (self.peripheral.state == CBPeripheralStateDisconnected) {
        return;
    }

    @synchronized(_task) {
        @synchronized(self) {
            self->_disconnectionError = nil;
            [_task begin:BleOperationOther];
            [self.centralManager cancelPeripheralConnection:self.peripheral];
        }

        [self waitForTask:_task until:kNoDeadline];

        if (self.peripheral.state != CBPeripheralStateDisconnected) {
            [self throwBasedOnError:_disconnectionError withFormat:@"Peripheral Disconnection"];
        }
    }
}

- (bool)isConnected {
    return self.peripheral.state == CBPeripheralStateConnected;
}

- (SimpleBLE::SharedPtrVector<SimpleBLE::ServiceBase>)getServices {
    SimpleBLE::SharedPtrVector<SimpleBLE::ServiceBase> service_list;
    for (CBService* service in self.peripheral.services) {
        // Build the list of characteristics for the service.
        SimpleBLE::SharedPtrVector<SimpleBLE::CharacteristicBase> characteristic_list;
        for (CBCharacteristic* characteristic in service.characteristics) {
            // Build the list of descriptors for the characteristic.
            SimpleBLE::SharedPtrVector<SimpleBLE::DescriptorBase> descriptor_list;
            for (CBDescriptor* descriptor in characteristic.descriptors) {
                descriptor_list.push_back(std::make_shared<SimpleBLE::DescriptorBase>(uuidToSimpleBLE(descriptor.UUID)));
            }

            bool can_read = (characteristic.properties & CBCharacteristicPropertyRead) != 0;
            bool can_write_request = (characteristic.properties & CBCharacteristicPropertyWrite) != 0;
            bool can_write_command = (characteristic.properties & CBCharacteristicPropertyWriteWithoutResponse) != 0;
            bool can_notify = (characteristic.properties & CBCharacteristicPropertyNotify) != 0;
            bool can_indicate = (characteristic.properties & CBCharacteristicPropertyIndicate) != 0;

            characteristic_list.push_back(std::make_shared<SimpleBLE::CharacteristicBase>(uuidToSimpleBLE(characteristic.UUID),
                                                                                          descriptor_list, can_read, can_write_request,
                                                                                          can_write_command, can_notify, can_indicate));
        }
        service_list.push_back(std::make_shared<SimpleBLE::ServiceBase>(uuidToSimpleBLE(service.UUID), characteristic_list));
    }

    return service_list;
}

- (SimpleBLE::ByteArray)read:(NSString*)service_uuid characteristic_uuid:(NSString*)characteristic_uuid {
    std::pair<CBService*, CBCharacteristic*> serviceAndCharacteristic = [self findServiceAndCharacteristic:service_uuid
                                                                                       characteristic_uuid:characteristic_uuid];

    CBCharacteristic* characteristic = serviceAndCharacteristic.second;

    // Check that the characteristic supports this feature.
    if ((characteristic.properties & CBCharacteristicPropertyRead) == 0) {
        std::string uuid = [characteristic_uuid UTF8String];
        throw SimpleBLE::Exception::OperationNotSupported("read", uuid);
    }

    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:characteristic_uuid];
    BleTask* task = characteristicExtras.task;

    @synchronized(task) {
        if (characteristic.isNotifying) {
            // If the characteristic is already notifying, we'll just wait for the next notification.
            @synchronized(self) {
                [task begin:BleOperationRead];
                characteristicExtras.value = nil;
            }

            [self waitForTask:task until:kNoDeadline];

            NSData* value = nil;
            @synchronized(self) {
                value = characteristicExtras.value;
            }

            if (value == nil) {
                [self throwBasedOnError:[self cancellationError] withFormat:@"Characteristic %@ Read", characteristic.UUID];
            }

            return SimpleBLE::ByteArray((const char*)value.bytes, value.length);

        } else {
            // Otherwise, we'll trigger a value read and wait for the response.
            @synchronized(self) {
                [task begin:BleOperationRead];
                [self.peripheral readValueForCharacteristic:characteristic];
            }

            [self waitForTask:task until:kNoDeadline];

            if (task.cancelled) {
                [self throwBasedOnError:[self cancellationError] withFormat:@"Characteristic %@ Read", characteristic.UUID];
            }

            if (task.error != nil) {
                [self throwBasedOnError:task.error withFormat:@"Characteristic %@ Read", characteristic.UUID];
            }

            return SimpleBLE::ByteArray((const char*)characteristic.value.bytes, characteristic.value.length);
        }
    }
}

- (void)writeRequest:(NSString*)service_uuid characteristic_uuid:(NSString*)characteristic_uuid payload:(NSData*)payload {
    std::pair<CBService*, CBCharacteristic*> serviceAndCharacteristic = [self findServiceAndCharacteristic:service_uuid
                                                                                       characteristic_uuid:characteristic_uuid];

    CBCharacteristic* characteristic = serviceAndCharacteristic.second;

    // Check that the characteristic supports this feature.
    if ((characteristic.properties & CBCharacteristicPropertyWrite) == 0) {
        std::string uuid = [characteristic_uuid UTF8String];
        throw SimpleBLE::Exception::OperationNotSupported("write_request", uuid);
    }

    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:characteristic_uuid];
    BleTask* task = characteristicExtras.task;

    @synchronized(task) {
        @synchronized(self) {
            [task begin:BleOperationWrite];
            [self.peripheral writeValue:payload forCharacteristic:characteristic type:CBCharacteristicWriteWithResponse];
        }

        // 一時的な radio congestion で write response が返らないケースに備えて 2 秒で打ち切る。
        [self waitForTask:task until:deadlineIn(std::chrono::seconds(2))];

        BOOL stillPending = NO;
        @synchronized(self) {
            stillPending = task.pending;
            if (stillPending) {
                [task abandon];
            }
        }

        if (stillPending) {
            throw SimpleBLE::Exception::OperationFailed(
                "Characteristic " + std::string([characteristic.UUID.UUIDString UTF8String]) + " Write Request timed out");
        }

        if (task.cancelled) {
            [self throwBasedOnError:[self cancellationError] withFormat:@"Characteristic %@ Write Request", characteristic.UUID];
        }

        if (task.error != nil) {
            [self throwBasedOnError:task.error withFormat:@"Characteristic %@ Write Request", characteristic.UUID];
        }
    }
}

- (void)writeCommand:(NSString*)service_uuid characteristic_uuid:(NSString*)characteristic_uuid payload:(NSData*)payload {
    std::pair<CBService*, CBCharacteristic*> serviceAndCharacteristic = [self findServiceAndCharacteristic:service_uuid
                                                                                       characteristic_uuid:characteristic_uuid];

    CBCharacteristic* characteristic = serviceAndCharacteristic.second;

    // Check that the characteristic supports this feature.
    if ((characteristic.properties & CBCharacteristicPropertyWriteWithoutResponse) == 0) {
        std::string uuid = [characteristic_uuid UTF8String];
        throw SimpleBLE::Exception::OperationNotSupported("write_command", uuid);
    }

    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:characteristic_uuid];
    BleTask* task = characteristicExtras.task;

    @synchronized(task) {
        // NOTE: This write is unacknowledged.
#if SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT
        // Read under the same lock as the write, so no other write of this
        // peripheral uses the credit in between.
        BOOL accepted = NO;
        @synchronized(self) {
            accepted = self.peripheral.canSendWriteWithoutResponse;
            if (accepted) {
                [self.peripheral writeValue:payload forCharacteristic:characteristic type:CBCharacteristicWriteWithoutResponse];
            }
        }

        if (!accepted) {
            throw SimpleBLE::Exception::OperationFailed("Characteristic " + std::string([characteristic.UUID.UUIDString UTF8String]) +
                                                        " Write Command refused: no write without response credit");
        }
#else
        @synchronized(self) {
            [self.peripheral writeValue:payload forCharacteristic:characteristic type:CBCharacteristicWriteWithoutResponse];
        }
#endif
    }
}

- (void)notify:(NSString*)service_uuid
    characteristic_uuid:(NSString*)characteristic_uuid
               callback:(std::function<void(SimpleBLE::ByteArray)>)callback {
    std::pair<CBService*, CBCharacteristic*> serviceAndCharacteristic = [self findServiceAndCharacteristic:service_uuid
                                                                                       characteristic_uuid:characteristic_uuid];

    CBCharacteristic* characteristic = serviceAndCharacteristic.second;

    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:characteristic_uuid];
    BleTask* task = characteristicExtras.task;

    @synchronized(task) {
        @synchronized(self) {
            [task begin:BleOperationNotifyState];
            characteristicExtras->valueChangedCallback = callback;
            [self.peripheral setNotifyValue:YES forCharacteristic:characteristic];
        }

        // CCCD write が反映されないと以後 notify が一切来なくなるので、長過ぎない範囲で
        // タイムアウトを入れる。2 秒は congestion 復帰でも十分な余裕。
        [self waitForTask:task until:deadlineIn(std::chrono::seconds(2))];

        BOOL stillPending = NO;
        @synchronized(self) {
            stillPending = task.pending;
            if (stillPending) {
                [task abandon];
            }
        }

        if (stillPending) {
            throw SimpleBLE::Exception::OperationFailed(
                "Characteristic " + std::string([characteristic.UUID.UUIDString UTF8String]) + " Notify/Indicate timed out");
        }

        if (!characteristic.isNotifying || task.error != nil) {
            [self throwBasedOnError:task.error withFormat:@"Characteristic %@ Notify/Indicate", characteristic.UUID];
        }
    }
}

- (void)indicate:(NSString*)service_uuid
    characteristic_uuid:(NSString*)characteristic_uuid
               callback:(std::function<void(SimpleBLE::ByteArray)>)callback {
    [self notify:service_uuid characteristic_uuid:characteristic_uuid callback:callback];
}

- (void)unsubscribe:(NSString*)service_uuid characteristic_uuid:(NSString*)characteristic_uuid {
    std::pair<CBService*, CBCharacteristic*> serviceAndCharacteristic = [self findServiceAndCharacteristic:service_uuid
                                                                                       characteristic_uuid:characteristic_uuid];

    CBCharacteristic* characteristic = serviceAndCharacteristic.second;

    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:characteristic_uuid];
    BleTask* task = characteristicExtras.task;

    @synchronized(task) {
        @synchronized(self) {
            [task begin:BleOperationNotifyState];
            characteristicExtras->valueChangedCallback = nil;
            [self.peripheral setNotifyValue:NO forCharacteristic:characteristic];
        }

        [self waitForTask:task until:kNoDeadline];

        if (characteristic.isNotifying || task.error != nil) {
            [self throwBasedOnError:task.error withFormat:@"Characteristic %@ Unsubscribe", characteristic.UUID];
        }
    }
}

- (SimpleBLE::ByteArray)read:(NSString*)service_uuid
         characteristic_uuid:(NSString*)characteristic_uuid
             descriptor_uuid:(NSString*)descriptor_uuid {
    std::pair<CBService*, CBCharacteristic*> serviceAndCharacteristic = [self findServiceAndCharacteristic:service_uuid
                                                                                       characteristic_uuid:characteristic_uuid];

    CBCharacteristic* characteristic = serviceAndCharacteristic.second;
    CBDescriptor* descriptor = [self findDescriptor:descriptor_uuid characteristic:characteristic];

    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:characteristic_uuid];
    DescriptorExtras* descriptorExtras = [characteristicExtras.descriptorExtras objectForKey:descriptor_uuid];
    BleTask* task = descriptorExtras.task;

    @synchronized(task) {
        @synchronized(self) {
            [task begin:BleOperationRead];
            [self.peripheral readValueForDescriptor:descriptor];
        }

        [self waitForTask:task until:kNoDeadline];

        if (task.cancelled) {
            [self throwBasedOnError:[self cancellationError] withFormat:@"Descriptor %@ Read", descriptor.UUID];
        }

        if (task.error != nil) {
            [self throwBasedOnError:task.error withFormat:@"Descriptor %@ Read", descriptor.UUID];
        }

        const char* bytes = (const char*)[descriptor.value bytes];

        return SimpleBLE::ByteArray(bytes, [descriptor.value length]);
    }
}

- (void)write:(NSString*)service_uuid
    characteristic_uuid:(NSString*)characteristic_uuid
        descriptor_uuid:(NSString*)descriptor_uuid
                payload:(NSData*)payload {
    std::pair<CBService*, CBCharacteristic*> serviceAndCharacteristic = [self findServiceAndCharacteristic:service_uuid
                                                                                       characteristic_uuid:characteristic_uuid];

    CBCharacteristic* characteristic = serviceAndCharacteristic.second;
    CBDescriptor* descriptor = [self findDescriptor:descriptor_uuid characteristic:characteristic];

    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:characteristic_uuid];
    DescriptorExtras* descriptorExtras = [characteristicExtras.descriptorExtras objectForKey:descriptor_uuid];
    BleTask* task = descriptorExtras.task;

    @synchronized(task) {
        @synchronized(self) {
            [task begin:BleOperationWrite];
            [self.peripheral writeValue:payload forDescriptor:descriptor];
        }

        [self waitForTask:task until:kNoDeadline];

        if (task.cancelled) {
            [self throwBasedOnError:[self cancellationError] withFormat:@"Descriptor %@ Write", descriptor.UUID];
        }

        if (task.error) {
            [self throwBasedOnError:task.error withFormat:@"Descriptor %@ Write", descriptor.UUID];
        }
    }
}

#pragma mark - Auxiliary methods

// Returns as soon as the task is no longer pending, or at the deadline. The
// generation is read before the state, so an end between the two is not missed.
- (void)waitForTask:(BleTask*)task until:(std::chrono::steady_clock::time_point)deadline {
    while (task != nil) {
        const uint64_t generation = [task generation];
        @synchronized(self) {
            if (!task.pending) return;
        }
        if (![task waitPast:generation until:deadline]) return;
    }
}

// Why an operation was cancelled: the disconnection, or nil when the services
// changed on a live link (the last disconnection's reason is an old one then).
- (NSError*)cancellationError {
    return self.peripheral.state == CBPeripheralStateConnected ? nil : self.disconnectionError;
}

// Caller holds @synchronized(self).
- (void)cancelPendingOperations {
    [_task finish];
    for (CharacteristicExtras* characteristicExtras in self.characteristicExtras.allValues) {
        [characteristicExtras.task cancel];
        for (DescriptorExtras* descriptorExtras in characteristicExtras.descriptorExtras.allValues) {
            [descriptorExtras.task cancel];
        }
    }
}

- (CBService*)findService:(NSString*)uuid {
    CBUUID* service_uuid = [CBUUID UUIDWithString:uuid];

    for (CBService* service in self.peripheral.services) {
        if ([service.UUID isEqual:service_uuid]) {
            return service;
        }
    }

    throw SimpleBLE::Exception::ServiceNotFound([uuid UTF8String]);
}

- (CBCharacteristic*)findCharacteristic:(NSString*)uuid service:(CBService*)service {
    CBUUID* characteristic_uuid = [CBUUID UUIDWithString:uuid];

    if (service == nil) {
        throw SimpleBLE::Exception::BaseException("Invalid service parameter.");
    }

    for (CBCharacteristic* characteristic in service.characteristics) {
        if ([characteristic.UUID isEqual:characteristic_uuid]) {
            return characteristic;
        }
    }

    throw SimpleBLE::Exception::CharacteristicNotFound([uuid UTF8String]);
}

- (CBDescriptor*)findDescriptor:(NSString*)uuid characteristic:(CBCharacteristic*)characteristic {
    CBUUID* descriptor_uuid = [CBUUID UUIDWithString:uuid];

    for (CBDescriptor* descriptor in characteristic.descriptors) {
        if ([descriptor.UUID isEqual:descriptor_uuid]) {
            return descriptor;
        }
    }

    throw SimpleBLE::Exception::DescriptorNotFound([uuid UTF8String]);
}

- (std::pair<CBService*, CBCharacteristic*>)findServiceAndCharacteristic:(NSString*)service_uuid
                                                     characteristic_uuid:(NSString*)characteristic_uuid {
    CBService* service = [self findService:service_uuid];
    CBCharacteristic* characteristic = [self findCharacteristic:characteristic_uuid service:service];
    return std::pair<CBService*, CBCharacteristic*>(service, characteristic);
}

- (void)throwBasedOnError:(NSError*)error withFormat:(NSString*)format, ... {
    va_list argList;
    va_start(argList, format);
    NSString* formattedString = [[NSString alloc] initWithFormat:format arguments:argList];
    va_end(argList);

    if (error == nil) {
        NSString* exceptionMessage = [NSString stringWithFormat:@"%@ failed", formattedString];
        NSLog(@"%@", exceptionMessage);
        throw SimpleBLE::Exception::OperationFailed([exceptionMessage UTF8String]);
    } else {
        NSString* errorMessage = [error localizedDescription];
        NSString* exceptionMessage = [NSString stringWithFormat:@"%@ failed: %@", formattedString, errorMessage];
        NSLog(@"%@", exceptionMessage);
        // Keep the reasons callers act on: by domain and code, never by the
        // (localized) message text.
        if ([error.domain isEqualToString:CBErrorDomain] && error.code == CBErrorPeerRemovedPairingInformation) {
            throw SimpleBLE::Exception::PeerRemovedPairing([exceptionMessage UTF8String]);
        }
        if ([error.domain isEqualToString:CBATTErrorDomain] &&
            (error.code == CBATTErrorInsufficientAuthentication || error.code == CBATTErrorInsufficientEncryption)) {
            throw SimpleBLE::Exception::LinkSecurityFailure();
        }
        throw SimpleBLE::Exception::OperationFailed([exceptionMessage UTF8String]);
    }
}

#pragma mark - CBCentralManagerDelegate

- (void)delegateDidConnect {
    @synchronized(self) {
        [_task finish];
    }
}

- (void)delegateDidFailToConnect:(NSError*)error {
    @synchronized(self) {
        _task.error = error;
        [_task finish];
    }
}

- (void)delegateDidDisconnect:(NSError*)error {
    @synchronized(self) {
        self->_disconnectionError = error;
        [self cancelPendingOperations];
    }
}

#pragma mark - CBPeripheralDelegate

- (void)peripheral:(CBPeripheral*)peripheral didModifyServices:(NSArray<CBService*>*)invalidatedServices {
    // NOTE: Whenever this method is called, any pending operations are cancelled. In addition to that,
    //       the provided list of services does NOT include any characteristics or descriptors, so need to
    //       clear pending flags for those as well.
    @synchronized(self) {
        [self cancelPendingOperations];
    }
}

- (void)peripheral:(CBPeripheral*)peripheral didDiscoverServices:(NSError*)error {
    @synchronized(self) {
        _task.error = error;
        [_task finish];
    }
}

- (void)peripheral:(CBPeripheral*)peripheral didDiscoverCharacteristicsForService:(CBService*)service error:(NSError*)error {
    @synchronized(self) {
        _task.error = error;
        [_task finish];
    }
}

- (void)peripheral:(CBPeripheral*)peripheral
    didDiscoverDescriptorsForCharacteristic:(CBCharacteristic*)characteristic
                                      error:(NSError*)error {
    @synchronized(self) {
        _task.error = error;
        [_task finish];
    }
}

- (void)peripheral:(CBPeripheral*)peripheral didUpdateValueForCharacteristic:(CBCharacteristic*)characteristic error:(NSError*)error {
    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:uuidToString(characteristic.UUID)];

    if (characteristic.isNotifying) {
        // If the characteristic is notifying, just save the value and trigger the callback.
        @synchronized(self) {
            characteristicExtras.value = characteristic.value;
            // Ends a read that waits for the next notification. No request was
            // sent for it, so this never consumes a late completion.
            if (characteristicExtras.value != nil) [characteristicExtras.task notified];
        }

        if (characteristicExtras->valueChangedCallback != nil) {
            characteristicExtras->valueChangedCallback(
                SimpleBLE::ByteArray((const char*)characteristic.value.bytes, characteristic.value.length));
        }

    } else {
        // If the characteristic is not notifying, then this is a response to a read request.
        BleTask* task = characteristicExtras.task;
        @synchronized(self) {
            [task complete:BleOperationRead error:error];
        }
    }
}

- (void)peripheral:(CBPeripheral*)peripheral didWriteValueForCharacteristic:(CBCharacteristic*)characteristic error:(NSError*)error {
    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:uuidToString(characteristic.UUID)];
    BleTask* task = characteristicExtras.task;

    @synchronized(self) {
        [task complete:BleOperationWrite error:error];
    }
}

- (void)peripheral:(CBPeripheral*)peripheral
    didUpdateNotificationStateForCharacteristic:(CBCharacteristic*)characteristic
                                          error:(NSError*)error {
    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:uuidToString(characteristic.UUID)];
    BleTask* task = characteristicExtras.task;

    @synchronized(self) {
        [task complete:BleOperationNotifyState error:error];
    }
}

- (void)peripheralIsReadyToSendWriteWithoutResponse:(CBPeripheral*)peripheral {
}

- (void)peripheral:(CBPeripheral*)peripheral didUpdateValueForDescriptor:(CBDescriptor*)descriptor error:(NSError*)error {
    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:uuidToString(descriptor.characteristic.UUID)];
    DescriptorExtras* descriptorExtras = [characteristicExtras.descriptorExtras objectForKey:uuidToString(descriptor.UUID)];
    BleTask* task = descriptorExtras.task;

    @synchronized(self) {
        [task complete:BleOperationRead error:error];
    }
}

- (void)peripheral:(CBPeripheral*)peripheral didWriteValueForDescriptor:(CBDescriptor*)descriptor error:(NSError*)error {
    CharacteristicExtras* characteristicExtras = [self.characteristicExtras objectForKey:uuidToString(descriptor.characteristic.UUID)];
    DescriptorExtras* descriptorExtras = [characteristicExtras.descriptorExtras objectForKey:uuidToString(descriptor.UUID)];
    BleTask* task = descriptorExtras.task;

    @synchronized(self) {
        [task complete:BleOperationWrite error:error];
    }
}

@end
