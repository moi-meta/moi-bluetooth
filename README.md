# moi-bluetooth

Foreground Bluetooth for Android ARM64 and x86-64, API 26 and later. Requires moi 2.8 or later in the 2.x series. Use `moi add moi-bluetooth@0.1.0` for paired Classic devices and secure RFCOMM. No background service, automatic pairing or system settings changes. Other platforms reject the Android-only package at resolution time.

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

Mount once under a stable key. The ready notification gives the Android API level as text. It means the provider is mounted. Check the adapter with `status!` on the same key. On API 31+ ask for `android.permission.BLUETOOTH_CONNECT` with `android/request-permission` in response to a user gesture. Wait for the grant. Read `paired!`, select an address and pass it with the peer's service UUID to `connect!`. No UUID is assumed.

## Classic operations

| Operation | Usage |
| --- | --- |
| `service key owner` | Mount a secure Bluetooth Classic service on a view. Wait for the ready event carrying the Android API level. The owner with a mounted service. |
| `status! key` | Read adapter availability and current grants without asking for permission. A request ID or #f. A successful reply contains UTF-8 ready, unsupported, disabled, paused, connect-denied or scan-denied. |
| `paired! key` | List paired Classic devices. Request BLUETOOTH_CONNECT first on Android 12 and later. A request ID or #f. Pass successful bytes to devices. |
| `devices bytes` | Parse a successful paired or discovery reply. A vector of vectors holding address, name and a paired boolean. |
| `connect! key address uuid timeout-ms` | Open a secure RFCOMM socket to an already paired device. Stop any discovery first. A request ID or #f. Wait for done before sending or reading. |
| `read! key limit timeout-ms` | Read once without blocking the UI. One pending read per service. Cancellation or timeout closes the connection. A request ID or #f. Successful replies contain 1 to limit bytes. |
| `write! key bytes timeout-ms` | Send 1–65536 bytes in order. A busy link rejects overload. Cancellation or timeout closes the socket. A request ID or #f. Done means flushed locally. Confirm delivery with the peer protocol. |
| `disconnect! key` | Close the current connection and cancel pending transfers. Safe to repeat. A request ID or #f. Successful replies contain no bytes. |

Accepted commands return a positive request ID. If the mount or a reply slot is unavailable the call returns `#f`. Match the ID in `(service-reply key id status bytes)`. Status is `done`, `error`, `timeout` or `cancelled`. Errors contain UTF-8 reasons such as `busy`, `not-paired`, `disconnected` and `io-error`. Keep deadlines within 1–600000 ms. Use `view/cancel-service-command!` with the ID to cancel. A link has a single reader, one writer and four queued writes. Write completion cannot prove receipt by a device. Timeout during I/O can leave a partial message on the wire. Reconcile with the peer before retrying.

## Optional discovery

Use `moi add moi-bluetooth --features discovery` and import `moi-bluetooth/discovery`. Only enable scanning when your app can truthfully set `"androidNeverForLocation": true` in `moi.json`. This declares the app never derives physical location from scan results. Some devices may be filtered. Ask separately for `android.permission.BLUETOOTH_SCAN` on API 31+ or `android.permission.ACCESS_FINE_LOCATION` on older devices. The base package has no scan or location declarations. See [Android Bluetooth permissions](https://developer.android.com/develop/connectivity/bluetooth/bt-permissions).

Wrap the same view with `(discovery/service :search owner)` and use `(discovery/scan! :search)` after its ready notification. The command completes at the end of one discovery pass, up to 128 unique devices, with a 30-second deadline. Parse bytes with `bluetooth/devices`. Stop discovery before connecting. Pause and unmount terminate pending work. Reconnect explicitly after resume.

## Testing

From the SDK checkout, run `moi test --suite package-probe --source ../moi-bluetooth --target x86_64 --serial emulator-5590` with an emulator serial. The probe checks the actual mounted adapter status without requesting a grant. For a hardware check, use a paired echo peripheral and its advertised UUID, test read and write together, deny permission, disconnect during a pending read and reconnect after Home. Device discovery and radio transmission require real hardware.
