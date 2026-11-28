// PeripheralBaseMacOS writeCommand: against a fake CBPeripheral whose
// canSendWriteWithoutResponse the test sets. No radio is used. Built twice by
// SIMPLEBLE_TEST_APPLE_WRITE_CREDIT: with the iOS policy (=1) the write is
// refused without credit and never sent later; with the macOS policy (=0) the
// earlier unchecked write is kept.
#import <CoreBluetooth/CoreBluetooth.h>
#import <Foundation/Foundation.h>

#import "PeripheralBaseMacOS.h"

#include <simpleble/Exceptions.h>

#include <cstdio>
#include <cstdlib>

#ifndef SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT
#error "Build with SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT set to 0 or 1"
#endif

static int failures = 0;

#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #condition); \
            failures++;                                                                 \
        }                                                                               \
    } while (0)

@interface FakeCreditPeripheral : NSObject<NSCopying>
@property(nonatomic) BOOL canSendWriteWithoutResponse;
@property(nonatomic, weak) id<CBPeripheralDelegate> delegate;
@property(nonatomic, strong) NSArray<CBService*>* services;
@property(nonatomic, strong) NSMutableArray<NSData*>* written;
@property(nonatomic) NSInteger withResponseWrites;
@end

@implementation FakeCreditPeripheral
- (instancetype)init {
    self = [super init];
    if (self) {
        _canSendWriteWithoutResponse = YES;
        _written = [[NSMutableArray alloc] init];
    }
    return self;
}
- (id)copyWithZone:(NSZone*)zone {
    return self;
}
- (void)writeValue:(NSData*)data forCharacteristic:(CBCharacteristic*)characteristic type:(CBCharacteristicWriteType)type {
    if (type == CBCharacteristicWriteWithoutResponse) {
        [self.written addObject:[data copy]];
    } else {
        self.withResponseWrites++;
    }
}
@end

static NSData* bytes(uint8_t tag) { return [NSData dataWithBytes:&tag length:1]; }

static bool write_command(PeripheralBaseMacOS* peripheral, NSData* payload) {
    try {
        [peripheral writeCommand:@"0000fff0-0000-1000-8000-00805f9b34fb"
             characteristic_uuid:@"0000fff1-0000-1000-8000-00805f9b34fb"
                         payload:payload];
        return true;
    } catch (const SimpleBLE::Exception::OperationFailed&) {
        return false;
    }
}

int main() {
    @autoreleasepool {
        CBMutableCharacteristic* characteristic = [[CBMutableCharacteristic alloc]
            initWithType:[CBUUID UUIDWithString:@"0000fff1-0000-1000-8000-00805f9b34fb"]
              properties:CBCharacteristicPropertyWriteWithoutResponse | CBCharacteristicPropertyWrite
                   value:nil
             permissions:CBAttributePermissionsWriteable];
        CBMutableService* service = [[CBMutableService alloc] initWithType:[CBUUID UUIDWithString:@"0000fff0-0000-1000-8000-00805f9b34fb"]
                                                                   primary:YES];
        service.characteristics = @[ characteristic ];

        FakeCreditPeripheral* fake = [[FakeCreditPeripheral alloc] init];
        fake.services = @[ service ];
        PeripheralBaseMacOS* peripheral = [[PeripheralBaseMacOS alloc] init:(CBPeripheral*)fake centralManager:nil];
        CHECK(fake.delegate == peripheral);

        // With credit: written at once, as before.
        CHECK(write_command(peripheral, bytes(1)));
        CHECK(fake.written.count == 1);

        // No credit.
        fake.canSendWriteWithoutResponse = NO;
        const bool second = write_command(peripheral, bytes(2));
#if SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT
        // iOS: refused, the caller learns it now, nothing is handed over.
        CHECK(!second);
        CHECK(fake.written.count == 1);
#else
        // macOS: unchanged best-effort write.
        CHECK(second);
        CHECK(fake.written.count == 2);
#endif

        // Credit back: only the new payload goes out; a refused one is never
        // sent late.
        fake.canSendWriteWithoutResponse = YES;
        CHECK(write_command(peripheral, bytes(3)));
#if SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT
        CHECK(fake.written.count == 2);
        CHECK([fake.written[0] isEqualToData:bytes(1)] && [fake.written[1] isEqualToData:bytes(3)]);
#else
        CHECK(fake.written.count == 3);
        CHECK([fake.written[2] isEqualToData:bytes(3)]);
#endif
        CHECK(fake.withResponseWrites == 0);

        // A characteristic without write-without-response still fails as before.
        CBMutableCharacteristic* readOnly = [[CBMutableCharacteristic alloc]
            initWithType:[CBUUID UUIDWithString:@"0000fff2-0000-1000-8000-00805f9b34fb"]
              properties:CBCharacteristicPropertyRead
                   value:nil
             permissions:CBAttributePermissionsReadable];
        service.characteristics = @[ characteristic, readOnly ];
        bool refused = false;
        try {
            [peripheral writeCommand:@"0000fff0-0000-1000-8000-00805f9b34fb"
                 characteristic_uuid:@"0000fff2-0000-1000-8000-00805f9b34fb"
                             payload:bytes(4)];
        } catch (const SimpleBLE::Exception::OperationNotSupported&) {
            refused = true;
        }
        CHECK(refused);
        CHECK(fake.written.count == (SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT ? 2U : 3U));
    }

    if (failures) {
        std::fprintf(stderr, "write command credit (policy %d): %d failure(s)\n", SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT, failures);
        return EXIT_FAILURE;
    }
    std::printf("write command credit (policy %d): with credit, without credit, credit back, unsupported PASS (fake peripheral)\n",
                SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT);
    return EXIT_SUCCESS;
}
