# Host integration

## Loading and notifications

Include `src/common/cr_api.h` and load the installed `cloud_redirect.dll` from
a host worker or the intended Steam integration process. The DLL pins its
module while initialized; a short-lived worker is the appropriate place to
probe a replaceable plugin. FlSteamLua must not load the DLL into Flutter only
to check capabilities.

`CR_InitCloudSave(steamPath, notify)` initializes hosted cloud-save integration.
The optional thread-safe notification callback receives severity, title and
message. Native errors are logged whether or not a callback is present. No
native notification path presents an operating-system dialog. A host should
marshal callbacks onto its own presentation queue.

A host that owns plugin updates writes `"auto_update_dll":false` in the plugin
configuration. It retains control of repository selection, hash verification,
replacement confirmation and rollback.

## Retained CLI entry point

The project no longer builds a standalone CLI executable. It still exports:

```cpp
extern "C" int CloudRedirect_CliMain(int argc, char** argv);
```

Pass a conventional argv with a host program name at index 0, `--cli` at index
1, the command at index 2 and its arguments afterward. For example:

```text
host --cli sync-remote-app <provider> <account_id> <app_id> <cloud_root>
```

This entry point is blocking; invoke it in a worker process. Ordinary command
results are JSON on stdout; errors and usage go to stderr. Migration streams
its progress records. Current commands include authentication status,
`list-remote-apps`, `list-remote-app-ids`, `list-remote-app-files`,
`delete-remote-app`, `list-blobs`, `download-blob`, `delete-blobs`,
`list-all-stats`, `sync-remote-app`, `sync-all-remote-apps`,
`prune-local-legacy-metadata`, `publish-full-manifest`, `gc-blobs`, `scan-all`
and `migrate`. Consult `src/common/cli.cpp` for each command's exact arguments
and result schema. The existing single-game synchronization flow requires
Steam to be closed; this is separate from live 760 management.

The worker may set `CLOUDREDIRECT_CONFIG_DIR` to an absolute configuration
directory for CLI operations. It is inherited only by that worker and allows
hosts and offline fixtures to use their own configuration without changing
the user's Roaming AppData files. Without it, the usual CloudRedirect
configuration directory is used. Folder statistics read the configured
`sync_path`, rather than treating a credential-file path as a folder.

## Steam760 capability and management ownership

Hosts query the installed DLL through its existing CLI entry point:

```text
host --cli provider-info steam760
```

A supported Windows DLL returns `success:true`, `provider:"steam760"`,
`layout:"files"` and `requires_steam_session:true`. This command does not
initialize the provider or connect to Steam. Run it in a short-lived host worker
and inspect the JSON result and exit code. Recheck after installation, removal,
path changes or external DLL replacement before presenting the native
`steam760` synchronization option. A release name or repository selection does
not establish the installed DLL's capabilities.

FlSteamLua owns, starts and stops its separate 760 management executable.
Its management operations do not pass through the CloudRedirect DLL. The DLL
owns live game synchronization and its native providers; it has no management
process API or dependency on a host executable. Hosts can also use the common
provider file interface below for account-checked game-file operations.

## Steam760 metadata provider

The Windows 760 implementation includes an `ICloudProvider` for CloudRedirect's
own metadata. The DLL owns a Steam UnifiedMessages connection and HTTP transfers.
Hosts write the absolute UTF-8 `steam_path` in `config.json`.
`provider:"steam760"` enables core synchronization. Game upload requests hand
their payloads to the core, which performs the server upload and commit within
the game's server batch.
Game uploads use `Cloud.ClientBeginFileUpload` and `Cloud.ClientCommitFileUpload`
so the original save timestamp and platform mask are preserved. The core sends
the requested HTTP blocks itself. Downloads unpack Steam's single-entry `z`
ZIP transport wrapper when wire and raw sizes differ, then verify the raw size
and SHA-1; ZIP files used as game saves retain their original bytes.

Conflict choices, exit-sync and nonblocking batch-completion notifications use
Steam's existing notification transport after rewriting the 760 route. These
callbacks must not open another Steam pipe and wait on the same dispatcher.
Batch completion still validates local pending/failed operations before sending;
the blocking completion RPC continues to require the server's response.

The game RPC adapter is separate from `ICloudProvider` file operations. Windows
hooks and the host RPC entry point delegate through `CloudRpc::Backend`; the 760
adapter owns request rewriting, native-query forwarding and batch notifications.
Steam paths, account access and the managed-game predicate are supplied during
initialization. The runtime does not read the hook module's global state.

The loopback server exposes registered uploads and published downloads through
opaque transfer handles and paths. Callers select upload decompression and the
download idle lifetime explicitly. The 760 runtime publishes downloads with a
15-minute retry window, refreshed by successful reads or publication of the same
account/game/content key. Temporary transfers remain separate from repository
blobs; their local requests never trigger a cloud-provider lookup.

Logical provider keys map to `cr/<accountId>/<appId>/<file>` in AppID 760.
The account statistics index is `cr/<accountId>/0/stats.json`; normal game files
stay under `st/<gameAppId>/`. Each index entry records `achievement_sync_mode`:
`json` or an absent field stores achievements inline, while `binary` reads them
from `cr/<accountId>/<gameAppId>/stats.bin`. The local setting controls future
uploads only. Binary upload completion precedes the index update and removal of
that game's inline `stats`, `achievements` and `crc_stats` fields. Other entries
remain unchanged. Achievement unlocks and per-device playtime are merged before
upload. `list-all-stats steam760` follows each entry's recorded format in a host CLI
worker. Steam must be running and logged in; cloud-disabled and account-mismatch
results fail without reporting an empty successful synchronization.

The provider checks each logical path's account against the signed-in Steam
user. Listing is limited to that user's `cr/` namespace. Uploads request a URL
with `Cloud.BeginHTTPUpload`, transfer the payload over HTTP, and require
`Cloud.CommitHTTPUpload` to confirm `file_committed`. Metadata writes download
the server copy and compare its bytes. The provider performs these operations
in memory within the DLL.

## Common provider file interface

`steam760` is registered in `CreateCloudProvider`, alongside folder, WebDAV,
S3/R2, Google Drive and OneDrive. Hosts use the same `ICloudProvider` file
operations. `CloudProviderView::Repository` remains the default for native
CloudRedirect metadata and statistics; `CloudProviderView::Files` exposes game
files for host management. Ordinary repository providers retain their existing
layout in either view.

For the Steam760 file view, logical keys are
`<accountId>/<gameAppId>/<relative filename>`. The provider converts these keys
to `st/<gameAppId>/<relative filename>` and verifies the signed-in account on
every operation. Hosts must not implement this mapping. Listings exclude `cr/`,
screenshots and other non-game namespaces. Empty account/game directories are
virtual: removing one succeeds only after a complete, account-checked listing
confirms no files remain. File reads and writes preserve binary bytes through
the DLL's own Steam and HTTP connections.

The DLL's `CloudRedirect_CliMain` exposes the same interface to process hosts:

```text
provider-info <provider>
provider-quota <provider> <absolute-init-path>
provider-files <provider> <absolute-init-path> <absolute-request-file>
```

`provider-info` reports `success`, `provider`, `layout` (`repository` or `files`)
and `requires_steam_session`. It does not initialize the provider or contact
Steam. `provider-quota` is available for the Windows `steam760` provider and
reports `identity`, `used_bytes`, `used_files`, `max_bytes` and `max_files`.
It shares the AppID 760 quota with screenshots and other AppID 760 data.
`provider-files` initializes the selected provider using the supplied
path. For `steam760`, this is a JSON configuration with the host's absolute
`steam_path`; for `folder`, it is the storage root.

The request is one strict UTF-8 JSON object with unique string fields:

```json
{"operation":"list","path":"123/12"}
{"operation":"read","path":"123/12/slot.sav","payload_path":"D:/temp/payload.bin"}
{"operation":"write","path":"123/12/slot.sav","payload_path":"D:/temp/payload.bin"}
{"operation":"check","path":"123/12/slot.sav"}
{"operation":"delete","path":"123/12/slot.sav"}
```

Requests are limited to 4 MiB and binary payloads to 64 MiB. `payload_path` is
required only for read/write and must be absolute. Logical paths use forward
slashes without traversal or empty segments; only list accepts an empty path.
All responses include the provider's layout and session requirement. Lists
return `complete`, flat recursive `entries` with `path`, `size`, Unix-second
`modified_time`, and `identity` for the observed session account, even when no
game files exist. Reads/writes return `size`, check returns `exists`, and delete
returns `accepted`. Errors return `success:false`, `error` and a nonzero CLI exit.
Binary bytes never appear in JSON or stdout.

A host can use this contract for common browsing, file details, export, backup
and restore. Repository-only operations that require manifests, change numbers
or content-addressed blobs apply only when `layout` is `repository`. A provider
requiring a Steam session must remain running and signed in during its remote
operations. For Steam760, a successful non-batch deletion is confirmed by a
fresh server inventory that no longer includes the filename. Duplicate delete
responses are idempotent, transient game upload commits are retried, and
metadata transfers wait while an active game batch occupies the account's
upload slots.
