# Changelog

## Unreleased

### Changed
- **`disconnect()` returns `Future<void>`** (was `void`) and completes once the platform has
  handled the request — on Windows, after `openvpn.exe` has been terminated and has exited, or has
  been given five seconds to. Await it before quitting the app: the old fire-and-forget call let
  `exit(0)` end the app with the teardown still queued. A failure the platform reports now reaches
  the caller instead of becoming an unhandled async error; Windows does not report one, and only
  logs a stop that fails.
- **Windows: a tunnel is no longer carried over to the next launch.** The plugin used to re-attach
  at startup to a running `openvpn.exe` and report `connected`. See the two Windows fixes below.
- **Windows: `setupTunnel()` throws when the setup fails.** It answered `false`, which the Dart side
  dropped, so a machine left without a TAP driver was reported as set up.
- **Windows: `initialize()` installs the TAP driver when it is missing.** It threw
  `TAP_DRIVER_REQUIRED` straight away, which on a first run kept a host from reaching the
  `setupTunnel()` that would have installed it. It still throws that when the driver cannot be
  installed.

### Fixed
- **Windows 11: `connect()` failed every time another VPN app held the ovpn-dco adapters.**
  OpenVPN exited with `All ovpn-dco adapters on this system are currently in use or disabled.`
  Such a start is now made again with TAP-Windows6, which is installed first if it is missing. A
  Wintun adapter no longer passes for a TAP one: OpenVPN is never started on Wintun here.
- **Windows: errors reached Dart garbled or cut short.** Flutter builds plugins with
  `_HAS_EXCEPTIONS=0`, where `std::runtime_error` keeps only a pointer to the string it was built
  from, and that string was freed before the message was read. `connect()` failed with text such as
  `OpenVPN failed to start: ?`, or with the start of OpenVPN's reason overwritten. The plugin's
  errors now hold their own message.
- **Windows: OpenVPN did not start in an app packaged as MSIX.** `connect()` failed with `OpenVPN
  failed to start` and the TAP driver was not installed. Windows keeps what a packaged app writes to
  `%LOCALAPPDATA%` in the package's own folder and shows it at the usual path to that app alone, so
  `openvpn.exe` was given a config path at which it found nothing. The plugin now uses the folder's
  real path.
- **Windows: a failed start did not say why.** The error is now the exit code with OpenVPN's own
  reason, which is read from its output when it fails before opening its log. The user's folder is
  left out of it, as is text that Dart could not decode.
- **Windows: the whole app was copied to `%LOCALAPPDATA%` on first run.** Only the six files OpenVPN
  needs are copied now, and `checkTunnelConfiguration()` looks for all that `openvpn.exe` needs to
  start, not for `openvpn.exe` alone. A copy that failed part of the way passed for a working one.
- **Windows: the tunnel outlived the app.** Quitting with a tunnel up, a crash, or ending the app
  from Task Manager left `openvpn.exe` running and the machine still routed through it.
  `openvpn.exe` now runs in a kill-on-close job object, so it ends with the app however the app
  ends.
- **Windows: startup could take over another program's OpenVPN.** The re-attach matched any process
  named `openvpn.exe` — OpenVPN GUI's or OpenVPN Connect's included — and a later disconnect
  terminated it. Only this plugin's own copy is considered now, by path, and only to end one that
  outlived the app that started it.
- **Windows: disconnecting froze the window for up to a second.** The stop runs on the platform
  thread, where it slept for 100 ms and then waited for the status monitor thread to finish its
  one-second sleep. The sleep is gone and the monitor is woken at once, so a stop now takes as long
  as `openvpn.exe` takes to exit. A reconnect, which stops the old tunnel first, gains the same.
- **Windows: connecting after the status monitor had failed crashed the app.** A monitor thread
  that ended on an exception stayed joinable, and the next `connect()` started a new one over it,
  which terminates the process. The `openvpn.exe` it had been watching was left running too.
  `connect()` now stops whatever is actually left of the previous connection first.
- **iOS/macOS: a tunnel that was reconnecting was reported as `unknown`.** Losing the network —
  airplane mode, say — puts the tunnel in the system's reasserting state, which had no status of
  its own here. Host apps tend to show `unknown` as disconnected, though the tunnel had not ended
  and came back by itself. It is `connecting` now, as on Android. A VPN configuration that is
  missing is `disconnected`, not `unknown`.
- **iOS/macOS example extensions: traffic left the tunnel during a reconnect.** They set
  `tunPersist = false`, which removes the tunnel's routes and DNS for the length of every
  reconnect. They set `true` now. An extension copied from them needs the same one-line change.
- **Android: a `.ovpn` with no client-auth directive crashed the host app process on connect.**
  `connect()` now rejects such a config with `err_connect`, and the bundled AAR fails it as an
  ordinary keystore error instead of `NullPointerException: alias == null` — which also covers the
  system-initiated service restart, a path `connect()` never sees.
- **Android: `ForegroundServiceDidNotStartInTimeException` on connect.** `OpenVPNService` now always
  posts its foreground notification in `onStartCommand` instead of skipping it whenever the host app
  had a notification on screen.
- **Android: `ActivityNotFoundException` from `LaunchVPN`.** It no longer tries to open ics's log
  window, which cannot exist under a host app's package.
- **Android: `ForegroundServiceDidNotStartInTimeException` on a quick reconnect.** A connect sent as
  soon as the previous connection reported `disconnected` could reach `OpenVPNService` while it was
  stopping itself: the app crashed, or the service stopped under the new connection. It now stops
  only when no later start has arrived, and stops before it leaves the foreground.
- **Android: `NullPointerException` in `OpenVPNService.onRevoke`.** A revoke that reached a service
  that had never started a connection crashed the app.

  AAR-side detail for these Android fixes: [`android/localmaven/PROVENANCE.md`](android/localmaven/PROVENANCE.md).

### Added
- **Tunnel statistics beyond Android.** `tunnelStatistics()` now works on iOS/macOS (the
  packet-tunnel extension answers an `OPENVPN_STATS` app message with the same JSON shape Android
  returns) and on Windows (OpenVPN writes a `--status` file, parsed in Dart via
  `VPNStatistics.fromStatusFile`). Host apps must forward `handleAppMessage` as the example
  extensions do. The Windows status file refreshes every 5s, so counters there step rather than
  stream. `latestHandshake` stays 0 on every platform — OpenVPN has no handshake.
- **Android support** via the ics-openvpn engine, bundled as a from-source AAR
  (`network.mysterium.openvpn:icsopenvpn`, built from `schwabe/ics-openvpn` v0.7.55 with current
  OpenSSL 3.4.1 / OpenVPN 2.7). See [`android/localmaven/PROVENANCE.md`](android/localmaven/PROVENANCE.md).
  - `OpenVPNService` runs in the app's main process and is registered with `BIND_VPN_SERVICE`.
  - Foreground notification styled to match `wireguard_dart` (VPN-key icon, profile-name title,
    cumulative `↑/↓` totals); no pause action.
  - Security-hardened AAR: stripped `QUERY_ALL_PACKAGES` and the exported remote-control API
    surface; no imposed app icon/label/theme.
- **`tunnelStatistics()`** — returns cumulative session traffic as `VPNStatistics`
  (`totalDownload`, `totalUpload`, `latestHandshake`). Implemented on Android.
- Reproducible AAR build pipeline: `scripts/build_android_aar.sh` + `scripts/icsopenvpn-mysterium-*.patch`.
- Redesigned example app (Material 3): paste-a-config field, live data usage, permission status,
  connect/disconnect with animated state.

### Notes
- Android consumers must add the bundled Maven repo and set `useLegacyPackaging = true`
  (see the README "Android Setup").
- ics-openvpn is GPLv2 — see the README licensing note.

## 0.0.1

* Initial release: iOS/macOS (NetworkExtension) and Windows (bundled OpenVPN) support.
