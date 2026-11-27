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

## Steam760 management interface, version 2

A host must find all four exports and require API version **2** before calling
`Start`. The version query and complete exports confirm the current interface
contract. Supported product variants are the upstream original DLL without 760
management and this modified DLL with the complete current interface. Unreleased
development DLLs are not compatibility or migration targets.

```cpp
uint32_t CR_Steam760GetApiVersion();
int32_t CR_Steam760Start(const char* steamPath, const char* helperPath,
                       const char* requestJson, uint32_t requestLen,
                       uint64_t* operationId);
int32_t CR_Steam760Poll(uint64_t operationId, char* resultJson,
                      uint32_t capacity, uint32_t* required);
bool CR_Steam760Release(uint64_t operationId);
```

`steamPath`, `helperPath` and request bytes use UTF-8. Paths must be absolute;
`steamPath` identifies the Steam installation and `helperPath` identifies the
host's independently installed `cloud760_tool.exe`. They may be in different
directories and contain spaces or non-ASCII characters. The DLL never searches
beside itself for a helper.

`requestLen` is the exact byte count without a terminating NUL and may not
exceed 4 MiB. The DLL validates the process/transport arguments. The helper
strictly parses business JSON before connecting to Steam; a malformed business
request is reported in its result. `Start` does not wait for Steam IPC. On
success it returns pending and a nonzero operation ID.

| Value | Constant | Meaning |
| --- | --- | --- |
| 0 | `CR_STEAM760_PENDING` | Operation is still running. |
| 1 | `CR_STEAM760_READY` | Result was copied to the host buffer. |
| -1 | `CR_STEAM760_INVALID_ARGUMENT` | Invalid process or transport argument. |
| -2 | `CR_STEAM760_NOT_FOUND` | Unknown or released operation ID. |
| -3 | `CR_STEAM760_START_FAILED` | Operation could not be started. |
| -4 | `CR_STEAM760_BUFFER_TOO_SMALL` | Allocate `required` bytes and poll again. |

`required` includes the terminating NUL. A null buffer with zero capacity
queries the required result size. Results up to 64 MiB remain available until
released. Release every operation after consuming its result. Releasing a
pending operation cancels it. The DLL uses a Windows Job with kill-on-close,
so exiting the worker also ends its helper. `CR_Shutdown` reclaims outstanding
operations. `Poll` cancels an operation after 120 seconds; hosts must continue
polling or explicitly release it. Polling checks process state without waiting
for Steam IPC. Cancellation permits up to one second for process teardown.

### Requests and results

```json
{"operation":"list"}
{"operation":"list","game_app_id":264710}
{"operation":"quota"}
{"operation":"delete","files":["st/264710/slot1.sav"]}
{"operation":"clear-game","game_app_id":264710}
{"operation":"clear-all"}
```

Each line is a separate request. A game ID is a positive uint32 excluding
760. It is mandatory for `clear-game` and optional only for `list`.
`clear-game` and filtered lists match exactly `st/<game_app_id>/`; game 12 does
not select `st/123/`, screenshots or unprefixed legacy files. `delete` uses full
filenames and can explicitly select legacy files. `clear-all` selects every
enumerated 760 file, including unrelated screenshots and legacy entries; an
omitted game ID never implies this operation.

Unknown and duplicate fields, malformed JSON, invalid combinations, NUL in
filenames and invalid game IDs are rejected by the helper before Steam loads.
Deletion snapshots filenames before issuing `FileDelete` calls, continues after
individual failures and never calls `FileForget` unconditionally.

Steam must already be running and logged in. The helper sets its own
`SteamAppId` and `SteamGameId` to 760 before loading the installation's
`steamclient64.dll`, then verifies `SteamUtils010::GetAppID()==760` before
obtaining RemoteStorage. No Steamworks redistributable is bundled.

Results contain `app_id:760` and an `ok` flag. Deletion results report accepted
and failed counts and a result for each file. **Accepted** means Steam's native
`FileDelete` returned true; it does not prove permanent remote removal. A list
is the inventory currently known to Steam and does not guarantee a complete
server inventory. Preserve 64-bit quota, size and timestamp values in the host.

Request and result use dedicated files between the DLL and helper. Steam
runtime stdout is not a JSON channel. The helper can report `ok:false` even
when its process successfully wrote a result, so inspect the result itself.

### Capability-gated host presentation

Only the actual installed DLL with version 2 and all three operation exports
supports this host contract. The selected release repository, a matching
version string or the presence of a helper are not capability evidence. A host
must recheck after installation, removal, path changes or external DLL changes.
The upstream original DLL and failed contract probes must hide the 760 route, page, entry and
storage option and reject business calls. Do not change an active `steam760`
provider silently when replacing the DLL.

## Steam760 metadata provider

The complete current Windows 760 implementation includes an `ICloudProvider`
for CloudRedirect's own metadata. It uses the host's helper and the same API-v2
process adapter; there is no intermediate-DLL compatibility path or independent
metadata API version. Hosts write absolute UTF-8 `steam_path` and
`steam760_helper_path` values in `config.json`. `provider:"steam760"` selects it
for metadata while game Cloud RPCs continue to use native Steam forwarding.

Logical provider keys map to `cr/<accountId>/<appId>/<file>` in AppID 760.
The consolidated achievements/statistics/playtime blob is
`cr/<accountId>/0/stats.json`; normal game files stay under `st/<gameAppId>/`.
The existing account merge combines achievement unlocks and per-device playtime
before upload. `list-all-stats steam760` reads the same provider in a host CLI
worker. Steam must be running and logged in; cloud-disabled and account-mismatch
results fail without reporting an empty successful synchronization.

The helper supports these storage requests in addition to management commands:

```json
{"operation":"storage-list","path":""}
{"operation":"storage-exists","path":"123/0/stats.json"}
{"operation":"storage-read","path":"123/0/stats.json","local_file":"D:\\temp\\payload.bin"}
{"operation":"storage-write","path":"123/0/stats.json","local_file":"D:\\temp\\payload.bin"}
{"operation":"storage-delete","path":"123/0/stats.json"}
```

`path` is a relative provider key; non-list requests require an account, app and
filename. The helper checks that the account is the currently signed-in Steam
user. Listing is limited to that user's `cr/` namespace. Binary transfers use
separate temporary files (up to 64 MiB) without increasing the 4 MiB JSON request
limit. A successful write includes native acceptance and identical local readback;
Steam owns server upload and synchronization, which requires separate live
cross-machine verification.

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
confirms no files remain. File reads and writes preserve binary bytes and use
the explicit host helper path.

The DLL's `CloudRedirect_CliMain` exposes the same interface to process hosts:

```text
provider-info <provider>
provider-files <provider> <absolute-init-path> <absolute-request-file>
```

`provider-info` reports `success`, `provider`, `layout` (`repository` or `files`)
and `requires_steam_session`. It does not initialize the provider or contact
Steam. `provider-files` initializes the selected provider using the supplied
path. For `steam760`, this is a JSON configuration with the host's absolute
`steam_path` and `steam760_helper_path`; for `folder`, it is the storage root.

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
operations. Delete acceptance retains the native meaning described above.
