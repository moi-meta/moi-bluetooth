#import <Foundation/Foundation.h>
#import <AppKit/NSWorkspace.h>
#import <IOBluetooth/IOBluetooth.h>
#include "bt_protocol.h"
#ifdef BT_GATT_HEADER
#import <CoreBluetooth/CoreBluetooth.h>
#endif

static void jsonReply(Sint64 token, NSArray *rows) {
    NSData *data = [NSJSONSerialization dataWithJSONObject:rows options:0 error:nil];
    if (!data || data.length > 1048576) bt_error(token, "too-large");
    else moi_service_reply(token, true, data.bytes, (int)data.length);
}
static NSArray *classicRow(IOBluetoothDevice *peer) {
    return @[[peer.addressString.uppercaseString stringByReplacingOccurrencesOfString:@"-" withString:@":"],
             peer.name ?: @"", @(peer.isPaired)];
}
static NSString *stringAt(NSData *data, NSUInteger pos, NSUInteger length) {
    return [[NSString alloc] initWithData:[data subdataWithRange:NSMakeRange(pos,length)]
                               encoding:NSASCIIStringEncoding];
}

@interface BTJob : NSObject
@property Sint64 token;
@property(copy) NSString *name;
@property(strong) NSData *data;
@end
@implementation BTJob
@end

// Each connection has its own delegate. Retired delegates cannot complete
// requests on a later connection, even if the OS reuses the device object.
@interface BTSession : NSObject <IOBluetoothRFCOMMChannelDelegate
#ifdef BT_INQUIRY_SECONDS
    , IOBluetoothDeviceInquiryDelegate
#endif
#ifdef BT_GATT_HEADER
    , CBCentralManagerDelegate, CBPeripheralDelegate
#endif
>
@property Sint64 mount;
@property BtMode mode;
@property BOOL retired;
@property(strong) NSMutableArray<BTJob *> *jobs;
@property(strong) BTJob *current;
@property(strong) IOBluetoothDevice *peer;
@property(strong) IOBluetoothRFCOMMChannel *channel;
@property(strong) NSMutableData *input;
@property NSUInteger offset;
@property Sint64 readToken;
@property int limit;
#ifdef BT_INQUIRY_SECONDS
@property(strong) IOBluetoothDeviceInquiry *inquiry;
#endif
#ifdef BT_GATT_HEADER
@property(strong) CBCentralManager *central;
@property(strong) CBPeripheral *device;
@property(strong) NSMutableDictionary *seen;
@property(strong) CBCharacteristic *target;
@property(strong) NSMutableSet *subscribed;
@property NSUInteger pending;
@property BOOL connected;
#endif
- (void)reset:(const char *)reason;
- (void)advance;
@end

@implementation BTSession
- (instancetype)init {
    if ((self = [super init])) {
        _jobs = [NSMutableArray array];
        _input = [NSMutableData data];
#ifdef BT_GATT_HEADER
        _subscribed = [NSMutableSet set];
#endif
    }
    return self;
}
- (void)reset:(const char *)reason {
    if (_retired) return;
    _retired = YES;
    if (_current) bt_error(_current.token, reason);
    if (_readToken) bt_error(_readToken, reason);
    for (BTJob *job in _jobs) bt_error(job.token, reason);
    [_jobs removeAllObjects];
    _current = nil;
    _readToken = 0;
#ifdef BT_INQUIRY_SECONDS
    [_inquiry setDelegate:nil];
    [_inquiry stop];
    _inquiry = nil;
#endif
    [_channel setDelegate:nil];
    [_channel closeChannel];
    _channel = nil;
    _peer = nil;
#ifdef BT_GATT_HEADER
    [_central stopScan];
    _device.delegate = nil;
    if (_device) [_central cancelPeripheralConnection:_device];
    _central.delegate = nil;
    _central = nil;
    _device = nil;
    _seen = nil;
#endif
}
- (void)finish:(const char *)error {
    if (_retired || !_current) return;
    if (error) bt_error(_current.token, error);
    else bt_text(_current.token, "");
    _current = nil;
    [self advance];
}
- (void)advance {
    if (_retired || _current || !_jobs.count) return;
    _current = _jobs.firstObject;
    [_jobs removeObjectAtIndex:0];
#ifdef BT_GATT_HEADER
    if (_mode == BT_BLE) {
        if (!_central) {
            _central = [[CBCentralManager alloc] initWithDelegate:self queue:nil
                          options:@{CBCentralManagerOptionShowPowerAlertKey:@NO}];
        } else [self performBLE];
        return;
    }
#endif
    if ([_current.name isEqual:@"connect"]) {
        if (_peer) return [self finish:"busy"];
        NSString *addr = stringAt(_current.data,0,17);
        for (IOBluetoothDevice *p in [IOBluetoothDevice pairedDevices])
            if ([classicRow(p)[0] isEqual:addr.uppercaseString]) { _peer = p; break; }
        if (!_peer) return [self finish:"not-paired"];
        if (_peer.isConnected) [self connectionComplete:_peer status:kIOReturnSuccess];
        else if ([_peer openConnection:self withPageTimeout:0 authenticationRequired:YES] != kIOReturnSuccess)
            [self reset:"connect-failed"];
    } else {
        _offset = 0;
        [self sendPart];
    }
}
- (void)connectionComplete:(IOBluetoothDevice *)device status:(IOReturn)status {
    if (_retired || device != _peer) return;
    if (status != kIOReturnSuccess || [device performSDPQuery:self] != kIOReturnSuccess)
        [self reset:"connect-failed"];
}
- (void)sdpQueryComplete:(IOBluetoothDevice *)device status:(IOReturn)status {
    if (_retired || device != _peer || !_current) return;
    NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:stringAt(_current.data,18,36)];
    unsigned char bytes[16];
    [uuid getUUIDBytes:bytes];
    IOBluetoothSDPUUID *service = [IOBluetoothSDPUUID uuidWithBytes:bytes length:16];
    IOBluetoothSDPServiceRecord *record = [device getServiceRecordForUUID:service];
    BluetoothRFCOMMChannelID cid = 0;
    if (status || !record || [record getRFCOMMChannelID:&cid] != kIOReturnSuccess)
        return [self reset:"missing-service"];
    IOBluetoothRFCOMMChannel *channel = nil;
    if ([device openRFCOMMChannelAsync:&channel withChannelID:cid delegate:self] != kIOReturnSuccess)
        return [self reset:"connect-failed"];
    _channel = channel;
}
- (void)rfcommChannelOpenComplete:(IOBluetoothRFCOMMChannel *)channel status:(IOReturn)status {
    if (_retired || channel != _channel) return;
    if (status || !channel.isOpen) [self reset:"connect-failed"];
    else [self finish:NULL];
}
- (void)rfcommChannelClosed:(IOBluetoothRFCOMMChannel *)channel {
    if (_retired || channel != _channel) return;
    moi_service_emit(_mount, "disconnected", "stream");
    [self reset:"disconnected"];
}
- (void)sendPart {
    if (!_channel.isOpen) return [self finish:"disconnected"];
    if (_offset == _current.data.length) return [self finish:NULL];
    UInt16 count = (UInt16)MIN(_channel.getMTU, _current.data.length - _offset);
    void *start = (unsigned char *)_current.data.bytes + _offset;
    _offset += count;
    if (!count || [_channel writeAsync:start length:count refcon:NULL] != kIOReturnSuccess)
        [self reset:"io-error"];
}
- (void)rfcommChannelWriteComplete:(IOBluetoothRFCOMMChannel *)channel refcon:(void *)refcon status:(IOReturn)status {
    if (_retired || channel != _channel) return;
    if (status) [self reset:"io-error"]; else [self sendPart];
}
- (void)flushRead {
    if (!_readToken || !_input.length) return;
    int n = (int)MIN(_input.length,(NSUInteger)_limit);
    moi_service_reply(_readToken,true,_input.bytes,n);
    [_input replaceBytesInRange:NSMakeRange(0,n) withBytes:NULL length:0];
    _readToken = 0;
}
- (void)rfcommChannelData:(IOBluetoothRFCOMMChannel *)channel data:(void *)bytes length:(size_t)size {
    if (_retired || channel != _channel) return;
    if (_input.length + size > 262144) {
        moi_service_emit(_mount, "disconnected", "overflow");
        return [self reset:"overflow"];
    }
    [_input appendBytes:bytes length:size];
    [self flushRead];
}
#ifdef BT_INQUIRY_SECONDS
- (void)deviceInquiryComplete:(IOBluetoothDeviceInquiry *)sender error:(IOReturn)error aborted:(BOOL)aborted {
    if (_retired || sender != _inquiry || !_current) return;
    NSMutableArray *rows = [NSMutableArray array];
    // Avoid name queries during inquiry. Reading names while scanning can deadlock IOBluetooth.
    if (!error && !aborted) {
        for (IOBluetoothDevice *p in sender.foundDevices) {
            if (rows.count >= 128) break;
            [rows addObject:classicRow(p)];
        }
        jsonReply(_current.token, rows);
    } else bt_error(_current.token,"scan-failed");
    _current = nil;
    _inquiry = nil;
}
#endif
#ifdef BT_GATT_HEADER
static NSString *canonical(CBUUID *uuid) {
    NSString *s = uuid.UUIDString.lowercaseString;
    if (s.length == 4) s = [@"0000" stringByAppendingString:s];
    return s.length == 8 ? [s stringByAppendingString:@"-0000-1000-8000-00805f9b34fb"] : s;
}
- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    if (_retired) return;
    if (central.state == CBManagerStatePoweredOn) {
        if (_current && !_device && !_seen) [self performBLE];
    } else if (central.state != CBManagerStateUnknown) {
        if (_connected) moi_service_emit(_mount, "disconnected", "radio");
        [self reset:central.state == CBManagerStateUnauthorized ? "connect-denied" :
                    central.state == CBManagerStateUnsupported ? "unsupported" : "disabled"];
    }
}
- (void)performBLE {
    BTJob *job = _current;
    if ([job.name isEqual:@"scan"]) {
        if (_device) return [self finish:"busy"];
        _seen = [NSMutableDictionary dictionary];
        [_central scanForPeripheralsWithServices:nil options:nil];
        __weak BTSession *weak = self;
        int ms = bt_number(job.data.bytes,(int)job.data.length);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)ms*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
            BTSession *s = weak;
            if (!s || s.retired || s.current != job) return;
            [s.central stopScan];
            jsonReply(job.token,s.seen.allValues);
            s.seen = nil;
            s.current = nil;
            [s advance];
        });
    } else if ([job.name isEqual:@"connect"]) {
        if (_device) return [self finish:"busy"];
        NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:stringAt(job.data,0,36)];
        _device = [_central retrievePeripheralsWithIdentifiers:@[uuid]].firstObject;
        if (!_device) return [self finish:"unavailable"];
        _device.delegate = self;
        [_central connectPeripheral:_device options:nil];
    } else {
        if (!_connected) return [self finish:"disconnected"];
        NSString *sid = stringAt(job.data,0,36).lowercaseString;
        NSString *cid = stringAt(job.data,36,36).lowercaseString;
        _target = nil;
        for (CBService *s in _device.services) if ([canonical(s.UUID) isEqual:sid])
            for (CBCharacteristic *c in s.characteristics) if ([canonical(c.UUID) isEqual:cid]) {
                if (_target) return [self finish:"missing-characteristic"];
                _target = c;
            }
        if (!_target) return [self finish:"missing-characteristic"];
        int n = (int)job.data.length-72;
        const char *error = bt_access((int)_target.properties,job.name.UTF8String,n);
        if (error) return [self finish:error];
        if ([job.name isEqual:@"read"]) [_device readValueForCharacteristic:_target];
        else if ([job.name isEqual:@"subscribe"]) {
            BOOL enabled = ((const unsigned char *)job.data.bytes)[72];
            if (_target.isNotifying == enabled) [self finish:NULL];
            else [_device setNotifyValue:enabled forCharacteristic:_target];
        } else {
            BOOL ack = (_target.properties & CBCharacteristicPropertyWrite) != 0;
            CBCharacteristicWriteType type = ack ? CBCharacteristicWriteWithResponse : CBCharacteristicWriteWithoutResponse;
            if (n > [_device maximumWriteValueLengthForType:type]) return [self finish:"invalid-size"];
            if (!ack && !_device.canSendWriteWithoutResponse) return [self finish:"busy"];
            [_device writeValue:[job.data subdataWithRange:NSMakeRange(72,n)] forCharacteristic:_target type:type];
            if (!ack) [self finish:NULL];
        }
    }
}
- (void)centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)peer
     advertisementData:(NSDictionary *)ad RSSI:(NSNumber *)rssi {
    if (_retired || !_seen) return;
    NSString *key = peer.identifier.UUIDString;
    if (_seen.count < 128 || _seen[key])
        _seen[key] = @[key,ad[CBAdvertisementDataLocalNameKey] ?: peer.name ?: @"",@NO,rssi];
}
- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peer {
    if (peer == _device && !_retired) [peer discoverServices:nil];
}
- (void)centralManager:(CBCentralManager *)central didFailToConnectPeripheral:(CBPeripheral *)peer error:(NSError *)error {
    if (peer == _device) [self reset:"connect-failed"];
}
- (void)centralManager:(CBCentralManager *)central didDisconnectPeripheral:(CBPeripheral *)peer error:(NSError *)error {
    if (_retired || peer != _device) return;
    if (_connected) moi_service_emit(_mount,"disconnected","link");
    [self reset:"disconnected"];
}
- (void)inventory {
    NSMutableArray *services = [NSMutableArray array];
    for (CBService *s in _device.services) {
        NSMutableArray *chars = [NSMutableArray array];
        for (CBCharacteristic *c in s.characteristics)
            [chars addObject:@[canonical(c.UUID),@(c.properties & 255)]];
        [services addObject:@[canonical(s.UUID),chars]];
    }
    _connected = YES;
    jsonReply(_current.token,services);
    _current = nil;
    [self advance];
}
- (void)peripheral:(CBPeripheral *)peer didDiscoverServices:(NSError *)error {
    if (_retired || peer != _device) return;
    if (error) return [self reset:"discovery-failed"];
    _pending = peer.services.count;
    if (!_pending) return [self inventory];
    for (CBService *s in peer.services) [peer discoverCharacteristics:nil forService:s];
}
- (void)peripheral:(CBPeripheral *)peer didDiscoverCharacteristicsForService:(CBService *)s error:(NSError *)error {
    if (_retired || peer != _device) return;
    if (error) return [self reset:"discovery-failed"];
    if (_pending && !--_pending) [self inventory];
}
- (void)peripheral:(CBPeripheral *)peer didUpdateValueForCharacteristic:(CBCharacteristic *)c error:(NSError *)error {
    if (_retired || peer != _device) return;
    if (c == _target && [_current.name isEqual:@"read"]) {
        if (error) return [self finish:"read-failed"];
        moi_service_reply(_current.token,true,c.value.bytes,(int)c.value.length);
        _current = nil;
        [self advance];
    } else if (!error && [_subscribed containsObject:c]) {
        bt_value(_mount,canonical(c.service.UUID).UTF8String,canonical(c.UUID).UTF8String,c.value.bytes,c.value.length);
    }
}
- (void)peripheral:(CBPeripheral *)peer didWriteValueForCharacteristic:(CBCharacteristic *)c error:(NSError *)error {
    if (!_retired && c == _target && [_current.name isEqual:@"write"]) [self finish:error ? "write-failed" : NULL];
}
- (void)peripheral:(CBPeripheral *)peer didUpdateNotificationStateForCharacteristic:(CBCharacteristic *)c error:(NSError *)error {
    if (_retired || c != _target || ![_current.name isEqual:@"subscribe"]) return;
    if (!error) {
        if (c.isNotifying) [_subscribed addObject:c]; else [_subscribed removeObject:c];
    }
    [self finish:error ? "subscribe-failed" : NULL];
}
#endif
@end

@interface BTRadio : NSObject
@property Sint64 mount;
@property BtMode mode;
@property BOOL paused;
@property(strong) BTSession *session;
@end
@implementation BTRadio
@end

static void *start(Sint64 id, BtMode mode) {
    BTRadio *r = [BTRadio new];
    r.mount = id;
    r.mode = mode;
    moi_service_emit(id,"ready","macos");
    return (__bridge_retained void *)r;
}
static void active(void *p, bool enabled) {
    BTRadio *r = (__bridge BTRadio *)p;
    r.paused = !enabled;
    if (!enabled) [r.session reset:"paused"];
}
static void stop(void *p) {
    BTRadio *r = (__bridge_transfer BTRadio *)p;
    [r.session reset:"closed"];
}
static void cancel(void *p, Sint64 id) {
    BTSession *s = ((__bridge BTRadio *)p).session;
    if (s.current.token == id || s.readToken == id) { [s reset:"cancelled"]; return; }
    for (BTJob *job in s.jobs.copy) if (job.token == id) [s.jobs removeObject:job];
}
static void command(void *p, Sint64 id, const char *name, const void *buf, int n, int timeout) {
    BTRadio *r = (__bridge BTRadio *)p;
    if (!bt_valid(r.mode,name,buf,n)) return bt_error(id,"invalid");
    if (!strcmp(name,"disconnect")) { [r.session reset:"disconnected"]; bt_text(id,""); return; }
    // macOS owns PIN entry and confirmation. Hand off to its Bluetooth pane.
    if (!strcmp(name,"capabilities")) return bt_capabilities(id,r.mode,false,true);
    if (!strcmp(name,"status")) {
        const char *status = "paused";
        if (!r.paused) {
            IOBluetoothHostController *controller = [IOBluetoothHostController defaultController];
            status = !controller ? "unsupported" : controller.powerState == kBluetoothHCIPowerStateON ? "ready" : "disabled";
#ifdef BT_GATT_HEADER
            if (@available(macOS 10.15, *)) if (r.mode == BT_BLE) {
                if ([CBCentralManager authorization] == CBManagerAuthorizationDenied ||
                    [CBCentralManager authorization] == CBManagerAuthorizationRestricted) status = "connect-denied";
            }
#endif
        }
        bt_text(id,status);
        return;
    }
    if (r.paused) return bt_error(id,"paused");
    if (!strcmp(name,"pair")) return bt_error(id,"unsupported");
    if (!strcmp(name,"settings")) {
        NSString *pane = @"x-apple.systempreferences:com.apple.preference.bluetooth";
        if (@available(macOS 13, *)) pane = @"x-apple.systempreferences:com.apple.BluetoothSettings";
        if ([[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:pane]]) bt_text(id,"");
        else bt_error(id,"unavailable");
        return;
    }
    if (!strcmp(name,"paired")) {
        NSMutableArray *list = [NSMutableArray array];
        for (IOBluetoothDevice *peer in [IOBluetoothDevice pairedDevices]) [list addObject:classicRow(peer)];
        jsonReply(id,list);
        return;
    }
    if (!r.session || r.session.retired) {
        r.session = [BTSession new];
        r.session.mount = r.mount;
        r.session.mode = r.mode;
    }
    BTSession *s = r.session;
    if (r.mode == BT_CLASSIC && !strcmp(name,"read")) {
        if (!s.channel.isOpen) return bt_error(id,"disconnected");
        if (s.readToken) return bt_error(id,"busy");
        s.readToken = id;
        s.limit = bt_number(buf,n);
        [s flushRead];
        return;
    }
#ifdef BT_GATT_HEADER
    if (r.mode == BT_BLE && !s.connected && strcmp(name,"connect") && strcmp(name,"scan"))
        return bt_error(id,"disconnected");

#endif
    if (s.current && (!strcmp(name,"connect") || !strcmp(name,"scan"))) return bt_error(id,"busy");
    if (s.jobs.count >= (r.mode == BT_CLASSIC ? 4 : 7)) return bt_error(id,"busy");
    BTJob *job = [BTJob new];
    job.token = id;
    job.name = [NSString stringWithUTF8String:name];
    job.data = [NSData dataWithBytes:buf length:n];
#ifdef BT_INQUIRY_SECONDS
    if (r.mode == BT_DISCOVERY) {
        s.current = job;
        s.inquiry = [IOBluetoothDeviceInquiry inquiryWithDelegate:s];
        s.inquiry.inquiryLength = BT_INQUIRY_SECONDS;
        if (!s.inquiry || [s.inquiry start] != kIOReturnSuccess) [s reset:"scan-failed"];
        return;
    }
#endif
    [s.jobs addObject:job];
    [s advance];
}

const MoiPluginV2 moi_moi_bluetooth_plugin = {0};
#define PROVIDER(symbol,mode) \
    static void *symbol##_open(Sint64 id) { return start(id,mode); } \
    const MoiDesktopService symbol = {symbol##_open,NULL,command,cancel,active,stop}
PROVIDER(moi_service_moi_bluetooth,BT_CLASSIC);
#ifdef BT_INQUIRY_SECONDS
PROVIDER(moi_service_moi_bluetooth_discovery,BT_DISCOVERY);
#endif
#ifdef BT_GATT_HEADER
PROVIDER(moi_service_moi_bluetooth_ble,BT_BLE);
#endif
