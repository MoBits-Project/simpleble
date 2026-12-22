// PeripheralBaseMacOS: the waits for CoreBluetooth's completions, against a
// fake CBPeripheral whose delegate callbacks run on one serial queue, as
// CoreBluetooth's do. No radio is used.
#import <CoreBluetooth/CoreBluetooth.h>
#import <Foundation/Foundation.h>

#import "PeripheralBaseMacOS.h"

#include <simpleble/Exceptions.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>
#include <vector>

static std::atomic<int> failures{0};

#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #condition); \
            failures++;                                                                 \
        }                                                                               \
    } while (0)

static NSString* const kService = @"0000fff0-0000-1000-8000-00805f9b34fb";
static NSString* const kData = @"0000fff1-0000-1000-8000-00805f9b34fb";
static NSString* const kDescriptor = @"00002901-0000-1000-8000-00805f9b34fb";

@interface FakeCharacteristic : CBMutableCharacteristic
@property(atomic) BOOL fakeNotifying;
@property(atomic, strong) NSData* fakeValue;
@end
@implementation FakeCharacteristic
- (BOOL)isNotifying {
    return self.fakeNotifying;
}
- (NSData*)value {
    return self.fakeValue;
}
@end

@interface FakeDescriptor : CBMutableDescriptor
@property(nonatomic, weak) CBCharacteristic* owner;
@end
@implementation FakeDescriptor
- (CBCharacteristic*)characteristic {
    return self.owner;
}
@end

@interface FakePeripheral : NSObject<NSCopying>
@property(atomic) CBPeripheralState state;
@property(atomic) BOOL canSendWriteWithoutResponse;
@property(atomic, weak) id<CBPeripheralDelegate> delegate;
@property(atomic, strong) NSArray<CBService*>* services;
@property(atomic, strong) dispatch_queue_t queue;
// Answer requests by themselves after this many microseconds; < 0: the test answers.
@property(atomic) int64_t answerAfterUs;
@property(atomic) int requests;
@property(atomic) int commands;
@end

@implementation FakePeripheral
- (instancetype)init {
    self = [super init];
    if (self) {
        _queue = dispatch_queue_create("fake.corebluetooth", DISPATCH_QUEUE_SERIAL);
        _canSendWriteWithoutResponse = YES;
        _answerAfterUs = 0;
    }
    return self;
}
- (id)copyWithZone:(NSZone*)zone {
    return self;
}
- (void)answer:(void (^)(void))block {
    if (self.answerAfterUs < 0) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, self.answerAfterUs * 1000), self.queue, block);
}
- (void)discoverServices:(NSArray*)uuids {
    [self answer:^{
      [self.delegate peripheral:(CBPeripheral*)self didDiscoverServices:nil];
    }];
}
- (void)discoverCharacteristics:(NSArray*)uuids forService:(CBService*)service {
    [self answer:^{
      [self.delegate peripheral:(CBPeripheral*)self didDiscoverCharacteristicsForService:service error:nil];
    }];
}
- (void)discoverDescriptorsForCharacteristic:(CBCharacteristic*)characteristic {
    [self answer:^{
      [self.delegate peripheral:(CBPeripheral*)self didDiscoverDescriptorsForCharacteristic:characteristic error:nil];
    }];
}
- (void)writeValue:(NSData*)data forCharacteristic:(CBCharacteristic*)characteristic type:(CBCharacteristicWriteType)type {
    if (type == CBCharacteristicWriteWithoutResponse) {
        self.commands++;
        return;
    }
    self.requests++;
    [self answer:^{
      [self.delegate peripheral:(CBPeripheral*)self didWriteValueForCharacteristic:characteristic error:nil];
    }];
}
- (void)readValueForCharacteristic:(CBCharacteristic*)characteristic {
    self.requests++;
    [self answer:^{
      [self.delegate peripheral:(CBPeripheral*)self didUpdateValueForCharacteristic:characteristic error:nil];
    }];
}
- (void)setNotifyValue:(BOOL)on forCharacteristic:(FakeCharacteristic*)characteristic {
    self.requests++;
    [self answer:^{
      characteristic.fakeNotifying = on;
      [self.delegate peripheral:(CBPeripheral*)self didUpdateNotificationStateForCharacteristic:characteristic error:nil];
    }];
}
- (void)writeValue:(NSData*)data forDescriptor:(CBDescriptor*)descriptor {
    self.requests++;
    [self answer:^{
      [self.delegate peripheral:(CBPeripheral*)self didWriteValueForDescriptor:descriptor error:nil];
    }];
}
- (void)readValueForDescriptor:(CBDescriptor*)descriptor {
    self.requests++;
    [self answer:^{
      [self.delegate peripheral:(CBPeripheral*)self didUpdateValueForDescriptor:descriptor error:nil];
    }];
}
@end

@interface FakeCentral : NSObject
@property(atomic, strong) FakePeripheral* fake;
@property(atomic, weak) PeripheralBaseMacOS* peripheral;
@end
@implementation FakeCentral
- (void)connectPeripheral:(CBPeripheral*)peripheral options:(NSDictionary*)options {
    dispatch_async(self.fake.queue, ^{
      self.fake.state = CBPeripheralStateConnected;
      [self.peripheral delegateDidConnect];
    });
}
- (void)cancelPeripheralConnection:(CBPeripheral*)peripheral {
    dispatch_async(self.fake.queue, ^{
      self.fake.state = CBPeripheralStateDisconnected;
      [self.peripheral delegateDidDisconnect:nil];
    });
}
@end

typedef std::chrono::steady_clock Clock;
static double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

static FakePeripheral* fake;
static FakeCharacteristic* data;
static PeripheralBaseMacOS* peripheral;

static NSData* bytes(uint8_t tag) { return [NSData dataWithBytes:&tag length:1]; }
static NSError* attError() { return [NSError errorWithDomain:CBATTErrorDomain code:CBATTErrorUnlikelyError userInfo:nil]; }

// 1: succeeded, 0: threw OperationFailed.
static int request() {
    try {
        [peripheral writeRequest:kService characteristic_uuid:kData payload:bytes(1)];
        return 1;
    } catch (const SimpleBLE::Exception::OperationFailed&) {
        return 0;
    }
}
static int command() {
    try {
        [peripheral writeCommand:kService characteristic_uuid:kData payload:bytes(2)];
        return 1;
    } catch (const SimpleBLE::Exception::OperationFailed&) {
        return 0;
    }
}
static void answerWrite(NSError* error) {
    dispatch_sync(fake.queue, ^{
      [peripheral peripheral:(CBPeripheral*)fake didWriteValueForCharacteristic:data error:error];
    });
}
static void dropLink() {
    dispatch_sync(fake.queue, ^{
      fake.state = CBPeripheralStateDisconnected;
      [peripheral delegateDidDisconnect:[NSError errorWithDomain:CBErrorDomain code:CBErrorConnectionTimeout userInfo:nil]];
    });
}
static bool reached(std::function<bool()> condition) {
    const auto start = Clock::now();
    while (!condition() && msSince(start) < 3000) std::this_thread::sleep_for(std::chrono::microseconds(200));
    return condition();
}
static double medianMs(std::function<void()> operation) {
    std::vector<double> times;
    for (int i = 0; i < 31; i++) {
        const auto start = Clock::now();
        operation();
        times.push_back(msSince(start));
    }
    std::sort(times.begin(), times.end());
    return times[times.size() / 2];
}
// Starts `operation` on its own thread while the fake answers nothing.
struct Pending {
    std::atomic<int> result{-1};
    std::thread thread;
    explicit Pending(std::function<int()> operation) {
        const int before = fake.requests;
        fake.answerAfterUs = -1;
        thread = std::thread([this, operation] {
            @autoreleasepool {
                result = operation();
            }
        });
        CHECK(reached([&] { return fake.requests > before; }));
    }
    int join() {
        thread.join();
        fake.answerAfterUs = 0;
        return result;
    }
};

static void testWakesOnCompletion() {
    // The completion comes 1 ms after the request; a 10 ms poll can never
    // return in less than 10 ms.
    fake.answerAfterUs = 1000;
    CHECK(medianMs([] { CHECK(request() == 1); }) < 8.0);
    CHECK(medianMs([] { (void)[peripheral read:kService characteristic_uuid:kData]; }) < 8.0);
    CHECK(medianMs([] { [peripheral write:kService characteristic_uuid:kData descriptor_uuid:kDescriptor payload:bytes(1)]; }) < 8.0);
    CHECK(medianMs([] {
              [peripheral notify:kService characteristic_uuid:kData callback:[](SimpleBLE::ByteArray) {}];
              [peripheral unsubscribe:kService characteristic_uuid:kData];
          }) < 16.0);
    fake.answerAfterUs = 0;
}

static void testError() {
    Pending write([] { return request(); });
    answerWrite(attError());
    CHECK(write.join() == 0);
    CHECK(request() == 1);  // The error stays with its own write.
}

static void testTimeoutAndLateCompletion() {
    Pending first([] { return request(); });
    const auto start = Clock::now();
    CHECK(first.join() == 0);
    CHECK(msSince(start) > 1800 && msSince(start) < 3500);

    // The first write's completion comes while the second waits: the second
    // goes on waiting, and gets its own (an error).
    Pending second([] { return request(); });
    answerWrite(nil);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(second.result == -1);
    answerWrite(attError());
    CHECK(second.join() == 0);
    CHECK(request() == 1);
}

static void testCommandPassesAPendingRequest() {
    const int before = fake.commands;
    Pending write([] { return request(); });
    const auto start = Clock::now();
    CHECK(command() == 1);
    CHECK(msSince(start) < 1000);  // Not until the request's 2 s limit.
    CHECK(fake.commands == before + 1 && write.result == -1);
#if SIMPLEBLE_APPLE_WRITE_COMMAND_NEEDS_CREDIT
    // Without credit it is still refused at once and never sent.
    fake.canSendWriteWithoutResponse = NO;
    CHECK(command() == 0);
    CHECK(fake.commands == before + 1 && write.result == -1);
    fake.canSendWriteWithoutResponse = YES;
#endif
    answerWrite(nil);
    CHECK(write.join() == 1);  // The command did not end the request.
}

static void testOtherCompletionsDoNotEndAWrite() {
    Pending write([] { return request(); });
    dispatch_sync(fake.queue, ^{
      [peripheral peripheral:(CBPeripheral*)fake didUpdateNotificationStateForCharacteristic:data error:attError()];
      [peripheral peripheral:(CBPeripheral*)fake didUpdateValueForCharacteristic:data error:attError()];
      [peripheral peripheralIsReadyToSendWriteWithoutResponse:(CBPeripheral*)fake];
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(write.result == -1);
    answerWrite(nil);
    CHECK(write.join() == 1);
}

static void testNotifyingRead() {
    [peripheral notify:kService characteristic_uuid:kData callback:[](SimpleBLE::ByteArray) {}];
    std::atomic<int> got{-1};
    std::thread reader([&] {
        @autoreleasepool {
            got = (int)(uint8_t)[peripheral read:kService characteristic_uuid:kData][0];
        }
    });
    for (int i = 0; i < 1000 && got < 0; i++) {
        dispatch_sync(fake.queue, ^{
          data.fakeValue = bytes(9);
          [peripheral peripheral:(CBPeripheral*)fake didUpdateValueForCharacteristic:data error:nil];
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    reader.join();
    CHECK(got == 9);
}

static void testDisconnect() {
    // A write whose link went away did not succeed.
    Pending write([] { return request(); });
    auto start = Clock::now();
    dropLink();
    CHECK(write.join() == 0);
    CHECK(msSince(start) < 1000);
    [peripheral connect];
    CHECK(request() == 1);

    // Nor does a read that waits for a notification hang.
    [peripheral notify:kService characteristic_uuid:kData callback:[](SimpleBLE::ByteArray) {}];
    std::atomic<int> result{-1};
    std::thread reader([&] {
        @autoreleasepool {
            try {
                (void)[peripheral read:kService characteristic_uuid:kData];
                result = 1;
            } catch (const SimpleBLE::Exception::OperationFailed&) {
                result = 0;
            }
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    dropLink();
    const bool ended = reached([&] { return result != -1; });
    CHECK(ended);
    if (!ended) std::_Exit(EXIT_FAILURE);
    reader.join();
    CHECK(result == 0);
    data.fakeNotifying = NO;
    [peripheral connect];
}

// Completions racing the start of each wait: none is missed.
static void testNoMissedWakeup() {
    fake.answerAfterUs = 0;
    const auto start = Clock::now();
    for (int i = 0; i < 5000; i++) CHECK(request() == 1);
    CHECK(msSince(start) < 20000);  // One missed wakeup costs 2 s and fails its write.
}

int main() {
    @autoreleasepool {
        data = [[FakeCharacteristic alloc]
            initWithType:[CBUUID UUIDWithString:kData]
              properties:CBCharacteristicPropertyWriteWithoutResponse | CBCharacteristicPropertyWrite | CBCharacteristicPropertyRead |
                         CBCharacteristicPropertyNotify
                   value:nil
             permissions:CBAttributePermissionsWriteable | CBAttributePermissionsReadable];
        FakeDescriptor* descriptor = [[FakeDescriptor alloc] initWithType:[CBUUID UUIDWithString:kDescriptor] value:@"data"];
        descriptor.owner = data;
        data.descriptors = @[ descriptor ];
        CBMutableService* service = [[CBMutableService alloc] initWithType:[CBUUID UUIDWithString:kService] primary:YES];
        service.characteristics = @[ data ];

        fake = [[FakePeripheral alloc] init];
        fake.services = @[ service ];
        FakeCentral* central = [[FakeCentral alloc] init];
        central.fake = fake;
        peripheral = [[PeripheralBaseMacOS alloc] init:(CBPeripheral*)fake centralManager:(CBCentralManager*)central];
        central.peripheral = peripheral;
        [peripheral connect];
        CHECK([peripheral isConnected]);

        testWakesOnCompletion();
        testError();
        testTimeoutAndLateCompletion();
        testCommandPassesAPendingRequest();
        testOtherCompletionsDoNotEndAWrite();
        testNotifyingRead();
        testDisconnect();
        testNoMissedWakeup();

        [peripheral disconnect];
        CHECK(![peripheral isConnected]);
    }
    if (failures) {
        std::fprintf(stderr, "gatt wait: %d failure(s)\n", failures.load());
        return EXIT_FAILURE;
    }
    std::printf("gatt wait: wake on completion, error, 2 s timeout, late completion, command during a request, disconnect, no missed wakeup PASS (fake peripheral)\n");
    return EXIT_SUCCESS;
}
