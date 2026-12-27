# moi-bluetooth

Foreground Bluetooth for Windows x64, Linux x64, macOS Apple silicon and Intel (preview), and Android API 26+ on ARM64 and x86-64. Requires moi 2.10.0 or later in the 2.x series. Use OS-assisted pairing or system settings before opening a Classic link. The package never changes radio settings. Use the live registry if your SDK snapshot predates this release.

```sh
moi add moi-bluetooth@0.4.0 --registry https://moi-meta.github.io/moi-registry/registry-sdk2.json
```

## Desktop setup

| Target | Backend and access |
| --- | --- |
| Windows | WinRT uses the default adapter, authenticated encrypted RFCOMM and GATT. Allow Bluetooth access in Windows settings. |
| Linux | BlueZ on the system bus, with access to Adapter1, Device1, ProfileManager1 and GATT. Scan or pair before connecting so the device is known to BlueZ. A Classic service UUID may already be registered by another client. |
| macOS preview | IOBluetooth handles Classic. CoreBluetooth handles BLE. The generated app includes the Bluetooth purpose string. Grant Bluetooth access when prompted. Use the opaque UUID returned by BLE scans on this Mac. CoreBluetooth does not report BLE pairing state, so that field is false. |

Use the same commands and service keys on each platform. Device identifiers are local to the current OS. Android permission requests and the location assertion below apply to Android builds only. Request foreground access before scanning. Check `status!` and handle denial, disabled hardware, unavailable adapters and disconnects. The ready payload is `windows`, `linux`, `macos` or the Android API level. `view/native-views?` tests visual embedding only.

## Mount and check the adapter

```scheme
(import
  moi
  moi/view
  moi-bluetooth:bluetooth)

(defview screen [message]
  (bluetooth/service :radio (view/label :message message)))

(defevent update [message event]
  (on :native-service [:radio "ready" sdk]
    => (bluetooth/status! :radio)
       message)
  (on :service-reply [:radio id :done bytes]
    => (utf8->string bytes))
  (else => message))

(view/run "Checking Bluetooth" update screen)
```

Mount once under a stable key. The ready notification gives the desktop OS name or Android API level as text. It means the provider is mounted. Check the adapter with `status!` on the same key. On API 31+ ask for `android.permission.BLUETOOTH_CONNECT` with `android/request-permission` in response to a user gesture. Wait for the grant. Read `paired!`, select an address and pass it with the peer's service UUID to `connect!`. No UUID is assumed.

## Pair a Classic device

Ask the **mounted service** about its commands with `bluetooth/capabilities!`. Match the request ID before decoding the reply. This describes the installed provider, independently of adapter power, the current permission grant, nearby peers and advertised service UUIDs. Check `status!` separately. A Classic service never opens an unpaired link.

```scheme
;; Run from a button handler after receiving the selected Classic address.
(defn begin-pairing [modes address]
  (cond
    (when (memq :pair modes) => (bluetooth/pair! :radio address 60000))
    (when (memq :settings modes) => (bluetooth/open-settings! :radio))
    (else => #f)))
```

| Service | Capability symbols |
| --- | --- |
| Classic | `:paired-rfcomm`, plus `:settings` and/or `:pair` where available |
| Optional discovery | `:discovery` |
| Optional BLE | `:gatt` |

Stop discovery first. Submit one request for a user-selected Classic address, such as a row from `bluetooth/devices`. Use a separate service key for each optional provider. On success refresh `paired!`, then call `connect!` with the device's actual RFCOMM UUID. BLE authentication remains under the OS's GATT policy.

- **Android** uses [system bonding](https://developer.android.com/reference/android/bluetooth/BluetoothDevice#createBond()) and Bluetooth settings. On Android 12+ request Nearby devices access (`BLUETOOTH_CONNECT`) before pairing. On API 26–30 direct pairing needs legacy `BLUETOOTH_ADMIN`, already present with discovery or BLE. Base-only apps on those versions use settings. This release adds no permissions.
- **Windows** uses [basic WinRT pairing](https://learn.microsoft.com/en-us/windows/apps/develop/devices-sensors/pair-devices) for an endpoint known to Windows. The settings action opens Bluetooth and devices.
- **Linux** uses [BlueZ Device1.Pair](https://manpages.debian.org/trixie/bluez/org.bluez.Device.5.en.html) with the default desktop agent. The peer must already be known to BlueZ. A graphical session with Blueman, GNOME Control Center or KDE System Settings can offer a settings handoff.
- **macOS preview** offers a best-effort handoff to the Bluetooth pane. Address-based pairing reports `unsupported`. Follow up with `paired!` when the user returns.

A successful settings reply confirms launch only. A successful pairing reply means paired or already paired. Always compare confirmation codes on the devices. Neither action takes a PIN or changes the radio's power. Handle errors such as `busy`, `connect-denied`, `permission-denied`, `unavailable`, `rejected` and `pair-failed`. Android can report the same bond failure for a refusal or a transport error. Cancelling or timing out stops the app's wait. An OS dialog may remain active. Recheck the bond before retrying. Never infer that cancellation removed a pairing.

## Classic operations

| Operation | Usage |
| --- | --- |
| `service key owner` | Mount a secure Bluetooth Classic service on a view. Wait for the ready event carrying the desktop OS name or Android API level. The owner with a mounted service. |
| `status! key` | Read adapter availability and current grants without asking for permission. A request ID or #f. A successful reply contains UTF-8 ready, unsupported, disabled, paused, connect-denied or scan-denied. |
| `capabilities! key` | Query the mounted provider's connection modes and OS actions. This does not prompt, scan or check current power and grants. Use status! for readiness. A request ID or #f. Decode the successful bytes with capabilities. |
| `capabilities bytes` | Decode capabilities! for one service. Classic supports :paired-rfcomm and may offer :settings and :pair. Discovery returns :discovery and BLE returns :gatt. A list of symbols. Malformed bytes raise an error. |
| `open-settings! key` | Open the system Bluetooth settings from a user action on the Classic key. Recheck status! and paired! after returning. A request ID or #f. Empty success means the OS accepted the handoff. No pairing or permission grant is implied. |
| `pair! key address timeout-ms` | Ask the OS to pair a selected Classic device with user consent. Check :pair first. Requires BLUETOOTH_CONNECT on Android 12+. Use settings on macOS. Cancel with view/cancel-service-command! to stop waiting. A request ID or #f. Empty success means paired or already paired. Refusal, cancellation or timeout can still require a paired! refresh. No socket opens. |
| `paired! key` | List paired Classic devices. Request BLUETOOTH_CONNECT first on Android 12 and later. A request ID or #f. Pass successful bytes to devices. |
| `devices bytes` | Parse a successful paired or discovery reply. A vector of vectors holding address, name and a paired boolean. |
| `connect! key address uuid timeout-ms` | Open a secure RFCOMM socket to an already paired device. Stop any discovery first. A request ID or #f. Wait for done before sending or reading. |
| `read! key limit timeout-ms` | Read once without blocking the UI. One pending read per service. Cancellation or timeout closes the connection. A request ID or #f. Successful replies contain 1 to limit bytes. |
| `write! key bytes timeout-ms` | Send 1–65536 bytes in order. A busy link rejects overload. Cancellation or timeout closes the socket. A request ID or #f. Done means flushed locally. Confirm delivery with the peer protocol. |
| `disconnect! key` | Close the current connection and cancel pending transfers. Safe to repeat. A request ID or #f. Successful replies contain no bytes. |

Accepted commands return a positive request ID. If the mount or a reply slot is unavailable the call returns `#f`. Match the ID in `(service-reply key id status bytes)`. Status is `done`, `error`, `timeout` or `cancelled`. Errors contain UTF-8 reasons such as `busy`, `not-paired`, `disconnected` and `io-error`. Keep deadlines within 1–600000 ms. Use `view/cancel-service-command!` with the ID to cancel. A link has a single reader, one writer and four queued writes. Write completion cannot prove receipt by a device. Timeout during I/O can leave a partial message on the wire. Reconcile with the peer before retrying.

## Optional discovery

Use `moi add moi-bluetooth --features discovery` and import `moi-bluetooth/discovery`. For Android, only enable scanning when your app can truthfully set `"androidNeverForLocation": true` in `moi.json`. This declares the app never derives physical location from scan results. Some devices may be filtered. Ask separately for `android.permission.BLUETOOTH_SCAN` on API 31+ or `android.permission.ACCESS_FINE_LOCATION` on older devices. The base package has no scan or location declarations. See [Android Bluetooth permissions](https://developer.android.com/develop/connectivity/bluetooth/bt-permissions).

Wrap the same view with `(discovery/service :search owner)` and use `(discovery/scan! :search)` after its ready notification. The command completes at the end of one discovery pass, up to 128 unique devices, with a 30-second deadline. Parse bytes with `bluetooth/devices`. Stop discovery before connecting. Pause and unmount terminate pending work. Reconnect explicitly after resume.

## Bluetooth Low Energy

Select `moi add moi-bluetooth --features ble` or `--features ble,discovery` and import `moi-bluetooth/ble`. On Android, both scanning features require the same location assertion and runtime grants above. Keep Classic, discovery and BLE service keys distinct. Use `bluetooth/status!` on the BLE key to check support and connect access. Request scan access before starting a scan.

| BLE operation | Behavior |
| --- | --- |
| `ble/service key owner` | Mount a foreground BLE central on a view. Select the ble feature. The owner carrying the BLE service. |
| `ble/scan! key duration-ms` | Scan for nearby peripherals once while disconnected. Up to 128 distinct addresses. A request ID or #f. Decode the successful bytes with ble/results. |
| `ble/connect! key address timeout-ms` | Open a GATT client and discover services automatically. A request ID or #f. Successful bytes contain the service inventory for ble/results. |
| `ble/disconnect! key` | Stop scanning, fail pending operations and close this GATT connection. A request ID or #f. Successful replies contain no bytes. |
| `ble/read! key service-id characteristic timeout-ms` | Queue one GATT read. The current connection serializes up to eight operations. A request ID or #f. Successful bytes contain the raw value. |
| `ble/write! key service-id characteristic bytes timeout-ms` | Write 1–512 bytes. Prefer an acknowledged write. For write-without-response only, limit the payload to 20 bytes. A request ID or #f. Wait for a done reply before assuming local completion. |
| `ble/subscribe! key service-id characteristic enabled? timeout-ms` | Set local notifications and write the client configuration descriptor. Uses indications if notifications are unavailable. A request ID or #f. Decode subsequent value events with ble/notification. |
| `ble/notification text` | Parse the value text of a native-service event. Notifications are best effort. A vector of service UUID, characteristic UUID and bytevector. |
| `ble/results bytes` | Parse the completed BLE scan or service inventory as JSON. A vector of scan rows or service rows as documented. |

A scan returns rows of device identifier, device name, paired boolean and RSSI. Pass that identifier to `ble/connect!`. A successful connection returns rows of service UUID and a vector of characteristic rows. Each characteristic row contains its UUID and Android properties bitmask. For example, to read a discovered Battery Level characteristic, use

```scheme
(ble/read! :peripheral
  "0000180f-0000-1000-8000-00805f9b34fb"
  "00002a19-0000-1000-8000-00805f9b34fb"
  5000)
```

Only unambiguous service and characteristic UUID pairs are accepted. Handle `(native-service key "value" text)` and `(native-service key "disconnected" status)` as best-effort events. Re-read state after reconnect and explicitly restore subscriptions. Cancelling a queued operation removes just that operation. Cancelling an in-flight operation closes the client to keep late callbacks away from the next connection. The app can reconnect with the same service key.

## Testing

Copy the [Android manual probe](tests/pair/main.moi) into a private project with the base package. Set `peer` in the copy to the address of a consenting test device. Check the initial status, request permission, attempt pairing, then verify the bond separately. Repeat with an existing bond. The [bond tests](tests/BondCheck.java) cover prompt outcomes and late events without changing any pairing. The release probe times capability decoding in five batches of 10,000 calls after warmup. This excludes radio and user interaction latency.

The [wire tests](tests/protocol.ss) check identifier handling and exact command bytes with a recording service. The [BlueZ test](tests/bluez.c) starts a private D-Bus daemon. It checks full-duplex RFCOMM with file descriptor passing, pause, a BLE scan, characteristic discovery, binary reads and writes, notifications and unsubscribe. The transport is simulated. See the [Linux CI job](.github/workflows/test.yml) for commands.

Run `moi test --suite package-probe --source ../moi-bluetooth` from the SDK checkout on each desktop. The [desktop fixture](tests/desktop/main.moi) mounts Classic, discovery and BLE from a release ZIP with `--features ble,discovery`. It checks the three command paths without accessing personal peripherals. [CI](.github/workflows/test.yml) runs both configurations on Linux and macOS.

The [JVM tests](tests/GattCheck.java) cover operation ordering, bounded backpressure, permission loss and late callbacks after reconnect. The [BLE fixture](tests/ble/main.moi) covers notification decoding and unavailable or disconnected devices. For a live check, scan for a known peripheral, confirm its inventory, read a known value, write only a safe test characteristic, enable and disable notifications, and repeat after reconnect. Simulated tests do not verify a physical peripheral.

From the SDK checkout, run `moi test --suite package-probe --source ../moi-bluetooth --target x86_64 --serial emulator-5590` with an emulator serial. The probe checks the actual mounted adapter status without requesting a grant. For a hardware check, use a paired echo peripheral and its advertised UUID, test read and write together, deny permission, disconnect during a pending read and reconnect after Home. Device discovery and radio transmission require real hardware.
