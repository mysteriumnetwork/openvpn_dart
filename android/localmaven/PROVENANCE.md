# Provenance — `icsopenvpn-0.7.55-myst.aar`

This AAR is the OpenVPN (ics-openvpn) native backend consumed by the `openvpn_dart`
Android plugin. It was **built from source** from auditable upstream code — it is NOT
an opaque third-party prebuilt. This file is the audit trail.

## Artifact
- **File:** `android/localmaven/network/mysterium/openvpn/icsopenvpn/0.7.55-myst/icsopenvpn-0.7.55-myst.aar`
- **Coordinate:** `network.mysterium.openvpn:icsopenvpn:0.7.55-myst`
- **Size:** ~33 MB
- **SHA-256:** `3d19e450abb5b58d9b7456e7fc1eb0f5e4eed9c7d4105f15e2ec17f654f8f37d`
- **Gradle variant built:** `:main:assembleSkeletonOvpn23Release`
  - `skeleton` flavor = VPN core engine **without** the ics-openvpn UI.
  - `ovpn23` flavor = OpenVPN3 C++ engine + OpenSSL.

## Modifications vs upstream v0.7.55
Library + resource changes so the AAR behaves as a well-mannered library and matches the app's
WireGuard notification (no functional/crypto change to the engine):
- dropped `FLAG_ACTIVITY_REORDER_TO_FRONT` from the notification tap intent — after the
  app is swiped from recents the task is gone, and reordering a dead task showed a black screen.
  Now uses `CLEAR_TOP | SINGLE_TOP` (matching wireguard_dart) so it cold-starts cleanly.
- notification byte-count shows **cumulative totals** (↑ total uploaded, ↓ total
  downloaded) to match wireguard_dart, instead of instantaneous speed (`statusline_bytecount` now
  uses the total args `%3$s`/`%1$s`).
- the foreground-notification tap intent (and the VpnService configure intent) opens
  the host app's launcher activity instead of ics's stripped `.activities.MainActivity` (which
  doesn't exist in the consumer app), so tapping the notification brings the app to the front /
  relaunches it.
- **`keepVPNAlive` is never scheduled.** `startOpenVPN` no longer calls
  `scheduleKeepVPNAliveJobService`. That periodic job restarted the tunnel ~15 min after the app
  process died, from a process with no Flutter engine — so no Dart state ran and none of the app's
  entitlement/session handling applied (a tunnel could come back up for a lapsed subscription and
  keep running until the app was next opened). Tunnels now only come up from an app-initiated
  connect. `endVpnService()` and `OpenVPNService.onCreate()` still call
  `unscheduleKeepVPNAliveJobService`, which also clears a job left pending by an earlier build.
  The class and its `BIND_JOB_SERVICE`-protected manifest entry are kept, so nothing can throw
  `IllegalArgumentException` for an undeclared job component.
  (Supersedes an earlier build that only changed this job to `setPersisted(false)`, because the persisted
  variant requires `RECEIVE_BOOT_COMPLETED` — removed above for hardening — and its absence crashed
  `startOpenVPN` on connect.)
- **Notification channels are created by `OpenVPNService`, not the `Application`.**
  `createNotificationChannels` moved from `ICSOpenVPNApplication` to
  `OpenVPNService.createNotificationChannels(Context)` and is called from `OpenVPNService.onCreate()`
  (`ICSOpenVPNApplication` now delegates to it, so the standalone app is unchanged). Because this AAR
  strips the application `android:name`, the host app keeps its own `Application` class and the
  channels were never created — and `OpenVPNService` can start with no host-app init at all
  (Always-on VPN, a stale keepalive job), where `startForeground()` on a nonexistent channel gets the
  process killed with `CannotPostForegroundServiceNotificationException`. Creating them in the
  service makes that impossible from any entry point. Channel names/descriptions still come from the
  upstream string resources, so they stay localized.
- **`KeyChain` is never asked for a null alias.** `VpnProfile.getKeyStoreCertificates` now throws
  `KeyChainException` when `mAlias` is null instead of calling `KeyChain.getPrivateKey(context, null)`,
  which throws `NullPointerException: alias == null`. `mAuthenticationType` defaults to
  `TYPE_KEYSTORE` and `ConfigParser` only moves it off that default when the config carries a
  client-auth directive (`cert`, `pkcs12`, `secret`, `auth-user-pass`, …), so any config that has
  none — blank, truncated, an error body, the wrong protocol — converts to a keystore profile that
  can never have an alias (picking one is ics's UI, which this build strips). The NPE landed on the
  service command thread (`startOpenVPN` → `getConfigFile` → `getExternalCertificates`) or on the
  thread `checkForRestart` spawns when the system restarts the service with the last connected
  profile; neither is caught, so it killed the whole host app process. `getExternalCertificates`
  already catches `KeyChainException`, logs it and returns null.
- **The foreground notification is always posted in `onStartCommand`.** Upstream guarded it with
  `Build.VERSION.SDK_INT <= M || !foregroundNotificationVisible()`, and that helper asks the
  `NotificationManager` for *all* of the app's active notifications ("assume for simplicity that all
  our notifications are foreground"). In a host app with push/local notifications that is true most
  of the time, so `startForeground()` was deferred to `mCommandHandler` and anything slow or throwing
  on the way there missed the `startForegroundService()` deadline →
  `ForegroundServiceDidNotStartInTimeException`. Re-posting is cheap: same channel, same notification
  id, so it updates the notification already on screen. `foregroundNotificationVisible()` and its
  `StatusBarNotification` import are deleted with it — the condition is retired, not replaced.
- **A start that arrives as a connection ends keeps the service.** `endVpnService()` called
  `stopForeground()` and then `stopSelf()`, after the OpenVPN thread had already reported
  `LEVEL_NOTCONNECTED`. A host app that reconnects on that report sends `startForegroundService()`
  into the gap. Landing between the two calls, the start found the service out of the foreground,
  `stopSelf()` brought it down while that start was still owed a `startForeground()`, and the system
  crashed the app with `ForegroundServiceDidNotStartInTimeException`. Landing just before, it was
  stopped under the new connection. The new `StartLedger` class fixes this:
  - `startOpenVPN` registers each OpenVPN process thread with the start that brought it up. That is
    later than delivery, so a delivered start that has not got there yet still counts as later.
  - When the thread ends, `openvpnStopped()` gets back that start's id. A reconnect cannot change it.
    If a newer connection has already replaced the thread, it gets `STALE` and skips
    `endVpnService()` entirely, as upstream's `setReplaceConnection()` intends for a replaced one.
  - The stop decision is posted to the main thread, where `onStartCommand` runs, so no start can be
    delivered and promoted between its two calls. It calls `stopSelfResult()` with that id first and
    leaves the foreground only if the stop took, so a later start keeps the service, its
    notification and its state listener.
  - The "ignore this start request" branch keeps the running connection only while it is still
    registered. Once it has ended, the start brings up its own, instead of holding a foreground
    service with nothing left to stop it.
  - `StartLedger` has no Android dependencies; the plugin unit-tests it against a model of the
    platform's start-id rules (`StartLedgerTest`).
- **`onRevoke()` no longer crashes a service that never connected.** The `stopVPN()` call it posts
  dereferenced `mManagement`, which only `startOpenVPN` sets. A revoke reaching an instance where that
  had not run threw `NullPointerException` on the command thread and killed the app.
- **`LaunchVPN.showLogWindow()` is a no-op.** It started
  `<host app package>.activities.LogWindow`, which only resolves when ics-openvpn *is* the app; in a
  host app the `ActivityNotFoundException` propagated out of `onCreate()`/`onActivityResult()` (and
  had the host app defined that name, it would have opened an unrelated activity). The log window is
  stripped from this build, so there is nothing to show.
- **Security hardening:** removed permissions and exported components that the headless
  connect flow never uses and that are unsafe for a consumer VPN app:
  - permissions: `QUERY_ALL_PACKAGES` (Play-restricted), `READ_EXTERNAL_STORAGE`,
    `RECEIVE_BOOT_COMPLETED`.
  - components: `ExternalOpenVPNService` (exported AIDL remote-control API), the
    `ConnectVPN`/`DisconnectVPN`/`PauseVPN`/`ResumeVPN` activity-aliases + `RemoteAction`,
    `GrantPermissionsActivity`, `ConfirmDialog`, `OnBootReceiver`. `LaunchVPN` and the skeleton
    flavor's no-op stub activities (`NotImplemented`, `LogWindow`, `Req`) made non-exported.
  Kept: `OpenVPNService` (BIND_VPN_SERVICE), `OpenVPNStatusService`, `DisconnectVPN` (notification
  action), `keepVPNAlive` (BIND_JOB_SERVICE-protected). The only `exported` components are these
  two, both system-permission-protected.
- removed the Pause/Resume notification action (`addVpnActionsToNotification`). The app
  has no pause concept; a paused tunnel (`LEVEL_VPNPAUSED`) would surface as an unhandled state.
  The Disconnect action is kept.
- foreground notification text aligned to the WireGuard pattern — title is just the
  profile name (`notifcation_title` `"OpenVPN - %s"` → `"%s"`) and the byte-count line
  (`statusline_bytecount`) is `Connected ↑ {upSpeed} ↓ {downSpeed}`.
- the foreground-notification small icon (`ic_stat_vpn` and the
  `ic_stat_vpn_offline`/`_outline`/`_empty_halo` drawables) now use the same VPN-key vector as
  wireguard_dart, for a consistent status-bar/notification icon across both protocols.
- Removed application-level branding from the library manifest: `android:name`
  (ICSOpenVPNApplication), `icon`, `roundIcon`, `label`, `theme`, `allowBackup`, `appCategory`,
  `supportsRtl`. The library no longer imposes ics-openvpn's icon/label/theme/Application on the
  host app (consumers need no `tools:replace`).
- Deleted the bundled launcher resources (`mipmap*/ic_launcher*`, `drawable/ic_launcher3_foreground`)
  so they cannot leak into a consumer app's launcher icon via resource merge.
- Removed `android:process=":openvpn"` from all services → they run in the app's main process.
  Required for correctness: `VpnStatus`/`ProfileManager` are per-process statics (status + the
  temporary profile must be visible to the service in-process), and it avoids the ANR-prone
  cross-process StatusListener bridge.

## Source
- **Upstream:** `schwabe/ics-openvpn`
- **Tag:** `v0.7.55`  (HEAD commit `f9e66b2845b03e5f67b81b8c0613e829a5484383`)
- **Submodules (pinned):**
  | Submodule | Commit |
  |---|---|
  | `main/src/main/cpp/openssl` (schwabe/platform_external_openssl) | `bd116192e16f53f3f91b0d0efc20dfd36e1cfac7` |
  | `main/src/main/cpp/openvpn` (schwabe/openvpn) | `e2e36469b41e59187297eaf3dd96cf0b71a70de0` |
  | `main/src/main/cpp/openvpn3` (schwabe/openvpn3) | `3e3cd518eadf0b8d9de441f095b841f93dd09fcc` |
  | `main/src/main/cpp/mbedtls` (ARMmbed/mbedtls) | `b1c8e41ae3b36a9a88e0cbee10ed38a577b54726` |
  | `main/src/main/cpp/lz4` (lz4/lz4) | `5ff839680134437dbf4678f3d0c7b371d84f4964` |
  | `main/src/main/cpp/asio` (chriskohlhoff/asio) | `03ae834edbace31a96157b89bf50e5ee464e5ef9` |

## Crypto versions shipped (verified in the submodule sources)
- **OpenSSL 3.4.1** (11 Feb 2025) — current, supported. (Contrast: the rejected
  `nizwar/openvpn_library` shipped EOL OpenSSL 1.1.1l.)
- **OpenVPN 2.7_git** (schwabe fork).

## Repackaging diff vs upstream v0.7.55
Upstream `main` is a `com.android.application`; an application module cannot be published
as a consumable AAR. The only changes made (no crypto/source/native changes):
- plugin `com.android.application` → `com.android.library`
- `android.applicationVariants.all { … }` → `android.libraryVariants.all { … }`
  (the SWIG OpenVPN3 binding-generation hook; `ApplicationVariant` → `LibraryVariant`)
- removed app-only blocks: `signingConfigs`, release signing wiring, `splits { abi }`,
  `bundle { codeTransparency }`, `versionCode`/`versionName`, `versionNameSuffix`
- `ndkVersion` pinned to the build host's installed NDK `28.2.13676358`
  (upstream pinned `28.0.12916984-rc2`)

## Build environment
- **Host:** macOS (Apple Silicon)
- **NDK:** `28.2.13676358`
- **SWIG:** 4.4.1
- **JDK:** 17, **Gradle:** 8.10.2, **AGP:** 8.8.0
- **CMake:** Android SDK / externalNativeBuild

## Verified at build time
- Native `.so` present for all 4 ABIs: `arm64-v8a`, `armeabi-v7a`, `x86`, `x86_64`.
- `classes.jar` contains `de.blinkt.openvpn.core.{ConfigParser, OpenVPNService, VpnStatus,
  VPNLaunchHelper, ProfileManager, IOpenVPNServiceInternal}` and `de.blinkt.openvpn.VpnProfile`.
- 16 KB page-size aligned (`LOAD` segment `Align 0x4000`) — Google Play compliant.

## How to reproduce
```
git clone --depth 1 --branch v0.7.55 https://github.com/schwabe/ics-openvpn.git
cd ics-openvpn && git submodule update --init --recursive --depth 1
# apply the repackaging diff to main/build.gradle.kts (application -> library; see above)
./gradlew :main:assembleSkeletonOvpn23Release
# output: main/build/outputs/aar/main-skeleton-ovpn23-release.aar
```
