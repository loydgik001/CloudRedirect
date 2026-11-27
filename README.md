# CloudRedirect

CloudRedirect redirects Steam Cloud save operations to a configured storage
provider. This fork publishes a Windows core DLL for integration by FlSteamLua
and other hosts. Configuration, authentication flows, progress and management
pages belong to the host application.

The project retains the native providers, save synchronization, AutoCloud,
statistics, host integration and experimental AppID 760 RPC redirection. The
original WPF and Qt/QML applications, Flatpak desktop packaging and standalone
CLI launchers have been removed. The original UI business logic can be read at
upstream commit `d00e36704873ac580c18b326eadd5a3a35bacfc1` in Git history.

This fork follows the archived Selectively11 project and the maintained
`huanyuejue/CloudRedirect` source. Original MIT license and copyright notices are
preserved. This fork's release repository is `LoyDgIk/CloudRedirect` on Gitee.

## Releases

Version **2.6.11** release attachments contain only:

- `cloud_redirect.dll`
- `cloud_redirect.dll.sha256`

The checksum uses the conventional `SHA256  cloud_redirect.dll` format. The
host verifies it before installing the DLL. `cloud760_tool.exe` is built,
installed, updated and removed by FlSteamLua; it is not part of this plugin's
release or build. Both source repositories build independently.

## Host integration

Public native declarations are in `src/common/cr_api.h`.
[Host integration](docs/HOST_API.md) describes notification callbacks, the
retained `CloudRedirect_CliMain` export and versioned 760 management operations.

The host writes `%APPDATA%\CloudRedirect\config.json`, manages provider
credentials and registers the games it handles. Providers include Google Drive,
OneDrive, Cloudflare R2, S3-compatible storage, a local or mapped folder, WebDAV
and the experimental Windows `steam760` mode. Keep `auto_update_dll` set to
`false` when the host manages plugin updates and repository selection.

The DLL logs native errors and forwards notifications to an optional host
callback. Without a callback it only logs them; it does not display dialogs.
The loopback HTTP server remains part of the native file-transfer core.

### Steam Cloud / AppID 760

A host may select `"provider":"steam760"` only after checking the installed
DLL's supported native interface. Game `264710` and filename `slot1.sav` become
AppID `760` and `st/264710/slot1.sav`. Different games use separate filename
namespaces and share the account's actual AppID 760 quota.

Native upload, commit, download, delete, upload batches and changelist flows
are adapted. Changelist adaptation preserves root tokens, timestamps,
tombstones, change numbers and delta status. Download replies restore the
original game's AppID. Other-game file details are rejected. Legacy
`Cloud.EnumerateUserFiles` is rejected for redirected games because its
pagination cannot produce a complete per-game inventory.

A host using `CR_HandleCloudRpc` must also install `CR_InstallVtableHooks` and
let unhandled Cloud RPCs continue through Steam's transport. The byte-buffer
interface cannot invoke Steam's yielding transport itself. Achievements,
statistics and playtime use a metadata cloud provider backed by the host's
760 helper. Its account blob lives at `cr/<accountId>/0/stats.json`, separate
from native game saves. Configure absolute `steam_path` and
`steam760_helper_path` values; both paths may differ from the DLL directory.
The current modified DLL includes this provider with the complete API-v2
contract, without a separate intermediate-build compatibility path.

The version-2 760 management interface accepts an explicit helper path. Steam
must be running and logged in. The helper binds to and verifies AppID 760 in a
separate process. Native `FileDelete` acceptance is reported as **accepted**;
it is not a confirmation of permanent deletion on Steam's servers. Live
retention, conflicts and restoration on another machine require separate
acceptance testing.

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
cmake --build build --config Release --target cloud_redirect steam760_rpc_tests steam760_api_tests steam760_provider_tests
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix build/package
```

For a core-only build without test executables, pass `-DBUILD_TESTING=OFF`.
Install places the DLL under `bin`, the API header under `include/CloudRedirect`
and the README/license under `share/doc/CloudRedirect`. Release attachments
remain the DLL and checksum only. Cleanup business parsing and execution tests
live with FlSteamLua's helper, while this repository tests native RPC rewriting
and the versioned process API.

Linux core sources remain available for native integration. Desktop packaging
and a standalone Linux launcher are not maintained by this fork.

See [v2.6.11 release notes](docs/releases/v2.6.11.md).
