# CloudRedirect

CloudRedirect redirects Steam Cloud save operations to a configured storage
provider. This fork publishes a Windows core DLL for integration by FlSteamLua
and other hosts. Configuration, authentication flows, progress and management
pages belong to the host application.

The project retains the native providers, save synchronization, AutoCloud,
statistics, host integration and experimental active AppID 760 transfers. The
original WPF and Qt/QML applications, Flatpak desktop packaging and standalone
CLI launchers have been removed. The original UI business logic can be read at
upstream commit `d00e36704873ac580c18b326eadd5a3a35bacfc1` in Git history.

This fork follows the archived Selectively11 project and the maintained
`huanyuejue/CloudRedirect` source. Original MIT license and copyright notices are
preserved. This fork's release repository is `LoyDgIk/CloudRedirect` on Gitee.

## Releases

Version **2.6.17** plugin packages contain only:

- `cloud_redirect.dll`
- `cloud_redirect.dll.sha256`

The checksum uses the conventional `SHA256  cloud_redirect.dll` format. The
host verifies it before installing the DLL. `cloud760_tool.exe` is built,
installed, updated and removed by FlSteamLua; it is not part of this plugin's
release or build. Both source repositories build independently.

Steam 760 management requires a host that launches its helper directly and
probes capabilities with `provider-info steam760`. FlSteamLua v0.1.26 and earlier
use the removed DLL management exports; update to a client build containing the
independent helper integration before using this plugin for 760 management.

## Host integration

Public native declarations are in `src/common/cr_api.h`.
[Host integration](docs/HOST_API.md) describes notification callbacks, the
retained `CloudRedirect_CliMain` export and native provider capabilities.

The host writes `%APPDATA%\CloudRedirect\config.json`, manages provider
credentials and registers the games it handles. Providers include Google Drive,
OneDrive, Cloudflare R2, S3-compatible storage, a local or mapped folder, WebDAV
and the experimental Windows `steam760` mode. Keep `auto_update_dll` set to
`false` when the host manages plugin updates and repository selection.

The DLL logs native errors and forwards notifications to an optional host
callback. Without a callback it only logs them; it does not display dialogs.
The loopback HTTP server remains part of the native file-transfer core.

### Steam Cloud / AppID 760

A host may select `"provider":"steam760"` after the installed DLL's
`provider-info steam760` CLI command confirms support. Game `264710` and filename `slot1.sav` become
AppID `760` and `st/264710/slot1.sav`. Different games use separate filename
namespaces and share the account's actual AppID 760 quota.

The DLL handles upload, commit, download, delete, upload batches and changelist
flows. It uses the signed-in Steam client's UnifiedMessages interface and
performs server HTTP transfers directly. Game uploads enter through the core's
loopback HTTP server, then complete through server upload and commit requests.
Batch IDs remain attached to uploads and deletions. Blocking completion waits
for the server's reply; completion notifications validate the local batch and
use Steam's existing notification transport. Metadata reads and writes wait while
an active game batch occupies the account's upload slots. Transient upload commits
are retried, and duplicate commit or delete acknowledgements remain idempotent.
Changelist adaptation preserves root tokens,
timestamps, tombstones, change numbers and delta status. Save download replies restore the
original game's AppID. UGC file details and explicitly public or shared uploads use Steam's
original transport. Legacy
`Cloud.EnumerateUserFiles` is rejected for redirected games because its
pagination cannot produce a complete per-game inventory.

Hosts can use `CR_HandleCloudRpc` for managed games. `CR_InstallVtableHooks`
connects Steam's native request and notification entry points to the same active
transfer core. Unhandled RPCs continue through Steam's transport. Achievements,
statistics and playtime use the DLL's direct metadata provider. Its account blob
lives at `cr/<accountId>/0/stats.json`, separate from game files. Configure an
absolute `steam_path` for the provider. Core transfers run through their own
Steam connections and leave the host process's Steam AppID environment intact.

FlSteamLua owns its 760 management tool and launches it directly. The DLL's
provider and game runtime own their Steam connections and transfers. Steam
must be running and logged in for either application to access the account's
cloud files.

A live provider upload, download and delete round trip has been verified.
Gameplay synchronization and restoration between two machines remain
unverified.

The host may read the shared AppID 760 quota through:

```text
provider-quota steam760 <absolute-init-path>
```

The response includes the observed `identity`, `used_bytes`, `used_files`,
`max_bytes` and `max_files`. Quota use is shared with screenshots and other
AppID 760 data.

### Achievement upload format

`achievement_sync_mode` selects `json` (default) or `binary` for future achievement
uploads on every provider. Binary uploads store statistics, unlocked achievements
and any locally available definitions in a per-game `stats.bin`; playtime remains
in the account `stats.json` with its existing per-device merge rules.

Each game's account JSON entry records its uploaded `achievement_sync_mode`.
Downloads follow that entry, independently of the receiving device's setting;
entries without the field use JSON. A successful binary upload changes only that
game's entry to `binary` and removes its inline statistics and achievements.
Other games remain unchanged. The common layer defines logical metadata keys;
provider adapters own the physical storage layout. Restart Steam to apply a
changed upload setting.

An unreadable account index is treated as empty and rebuilt from the games in
the current upload. Other games regain their index entries on a later upload;
their existing payload files remain in storage.

### WebDAV

The host writes `"provider":"webdav"` and sets `token_path` to its credentials
file (the default is `webdav_credentials.json`). Example credentials:

```json
{
  "url": "https://dav.example.com/remote.php/dav/files/user/",
  "username": "user",
  "password": "app-password",
  "auth": "basic",
  "key_prefix": "",
  "allow_insecure_http": false,
  "allow_insecure_tls": false,
  "timeout_sec": 0,
  "extra_headers": []
}
```

Supported authentication includes Basic, Digest, NTLM, Negotiate, Bearer and
anonymous access. `auto` negotiates after a 401 response. The provider appends
`CloudRedirect` to the collection unless already present. Paths support UTF-8.
Self-signed TLS needs `allow_insecure_tls`; explicit HTTP URLs permit plaintext
and produce a warning. A zero timeout uses the transport default (maximum
300 seconds). Plaintext credentials are rewritten with Windows DPAPI when first
read by the DLL. Restart Steam after changing the active provider.

## Build and test

Windows requires Visual Studio 2022 or Build Tools with C++ and CMake 3.20+.
No .NET, WPF, Qt or adjacent FlSteamLua checkout is required.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix build/package
```

For a core-only build without test executables, pass `-DBUILD_TESTING=OFF`.
With tests enabled, their executables and fixture libraries are written to
`build/tests/<configuration>`, separate from the plugin in `build/Release`.
Install places the DLL under `bin`, the API header under `include/CloudRedirect`
and the README/license under `share/doc/CloudRedirect`. Release attachments
remain the DLL and checksum only. Tests cover native RPC and notification
routing, active game transfers, provider operations and the host CLI.

Linux core sources remain available for native integration. Desktop packaging
and a standalone Linux launcher are not maintained by this fork.

See [v2.6.17 release notes](docs/releases/v2.6.17.md).
