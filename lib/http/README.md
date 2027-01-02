# lib/http

The FujiNet web UI and REST API, served by `esp_http_server` on the ESP32 and by mongoose on
FujiNet-PC, plus the outbound HTTP client each build uses.

## How it fits
- Started from `src/main.cpp`; the PC main loop also calls `fnHTTPD.service()`.
- Pages come from the www directory on `fsFlash`, which is the image generated from
  [data/webui/](../../data/webui/).
- Reads and writes `Config` from [lib/config/](../config/), and uses `fnPassword`, `fnSystem`,
  `fnWiFi`, `fnSDFAT`, `SYSTEM_BUS.theFuji` and the printer list.
- Consumers pick a client with a macro: `HTTP_CLIENT_CLASS` in [lib/FileSystem/](../FileSystem/),
  `GDRIVE_HTTP_CLIENT` and `GCAL_HTTP_CLIENT_CLASS` in
  [lib/network-protocol/](../network-protocol/).

## Build
ESP: globbed by `src/CMakeLists.txt` into every target; `mgHttpService.cpp` and `mgHttpClient.cpp`
compile to nothing. PC: `fujinet_pc.cmake` lists everything except `httpService.cpp`,
`fnHttpClient.cpp` and `webdav/`.

## Notes
The two servers have different handler signatures. Logic both need lives in `httpServiceApi`,
`httpServiceBrowse`, `fnSession`, `appKeyManager` and `fileManager` so the two cannot drift.

### SQL Databases

On Atari PC, enable experimental features on the home page to see SQL Databases.
The toggle only changes visibility. Use the executable and generated
`data/www` from the same `dist` directory. The default build has SQL disabled.

`GET /api/v1/sql` takes no query parameters or body. It follows the device
password policy, including open access if no password is set. Use a trusted
private network. Anyone with access can change SQL settings, rename or delete databases,
and plain HTTP does not protect credentials in transit. SQL responses use
`Cache-Control: no-store` and omit the wildcard origin header.

The JSON fields `compiled` and `state` distinguish disabled, unconfigured
and running (200), busy (202, retry later) and stopped (503). A running
service supplies local policy, effective limits if Q is enabled, catalog
status and a list of logical names, sources and access modes. See the
[database service](../database/README.md) for listing limits. The summary reports main file
bytes and ordinary application table counts when known. Select Manage
to open `/sql-admin` on enabled builds. No browser queries or imports.

Database-enabled builds also expose `/api/v1/sql/admin`. GET returns the
saved revision, effective configuration, environment override names, restart
and fault flags, managed policies and the last eight operation results.
POST requires an exact matching HTTP Origin and Host, `X-FujiNet-SQL: 1`,
and `Content-Type: application/json`. Send one flat JSON object up to 2048
bytes with a fresh 8–64 character lowercase hexadecimal or hyphenated id,
revision and empty confirmation. Send all saved settings together, or send
one name, identity and access (disabled, read or write). Unknown and duplicate
keys are rejected. The page uses the existing device session in both modes.

202 acknowledges submission only. Poll GET for the same id. Reuse that id
only for an identical retry. A conflict reports the affected counts. Force
requires a new id and the same request with the returned confirmation within
30 seconds. Review the target and counts first. Forced cleanup loses affected
unsaved work. An unresolved receipt cannot be forced. Refresh after an
unknown outcome and verify saved state before trying again. There is one
pending request slot. Jobs that wait over five seconds expire on dispatch.
No operation history is retained across process restart.

Run `python3 tests/sql_status.py /path/to/on/dist /path/to/off/dist`
with fresh Atari PC builds. Add `--browser` for the optional Node Playwright
Chromium checks. The tests use temporary configs, loopback and disposable
passwords. Use only the Python launcher to run the browser checks.

Run `python3 tests/sql_admin.py /path/to/on/dist` to exercise writes,
restarts and refusal paths with disposable configs.

`POST /api/v1/sql/catalog` uses the same session, headers, size limit,
id, revision, confirmation and operation history as settings changes.

| action | Other required fields |
| --- | --- |
| create | destination |
| rename | name, identity, destination |
| drop | name, identity, confirmDrop equal to name |

Use the current managed identity from GET admin. Names use 1–16 lowercase
ASCII letters, digits or underscores starting with a letter. The worker
rechecks availability and permissions even when submission succeeds.
Retained identical submissions return 200. Invalid input, origin, method,
id collision, content type and queue saturation can return 400, 403, 405,
409, 415 and 503 respectively. A changed target or revision requires a
fresh review. Never automatically repeat a request after history eviction.
Drop is permanent. See the database service notes before recovery.

Run `python3 tests/sql_catalog.py /path/to/on/dist` for catalog checks.

### Table definitions

Select a managed database in SQL Administration to open
`/sql-schema?db=NAME`. The optional `table` parameter selects a table.
This page uses the same device password policy as Administration.
If the device has no password, anyone who can reach it can change tables
and delete data. The local application access switch does not restrict
the administrator.

POST JSON to `/api/v1/sql/schema` with the administration headers above
and at most 2048 bytes. Use a fresh 8–64 character lowercase hexadecimal
or hyphenated `id` per step. Supply `action`, `name`, `identity` and
`revision` from the current managed entry and saved settings. Poll
GET `/api/v1/sql/schema/ID` for completion. A 202 response cannot
establish whether an operation ran. Only eight recent results are kept
in memory. After disconnect, eviction or restart, verify the schema.

1. Use `inspect` to load definitions and the schema version.
2. Send `preview` with `version`, `operation` and empty strings for
   `ticket`, `confirm` and `confirmation`. Review the generated SQL.
3. Send `apply` with the same definition and returned ticket within
   30 seconds. Another preview replaces the ticket. For a drop, set
   `confirm` to the exact object name. A conflict requires separate
   consent and the returned `confirmation` token to discard work.

Supported operations create, rename or drop a table, add, rename or drop
a column, and create or drop an index. The browser sends structured fields.
See [schema examples](../../tests/sql_schema.py) and
[worker limits](../database/README.md#direct-schema-changes-on-atari-pc).

For a definition change, use the same schema preview and apply workflow
with an operation containing exactly `kind` set to `rebuild`, `table`,
`before` and `after`. Both definitions are complete structured
`createTable` operations. The entire JSON request must fit in 2048 bytes.
Apply requires the exact table name in `confirm` and a fresh preview ticket
valid for 30 seconds. Changes to affected client work require separate
Force consent. See [examples](../../tests/sql_advanced.py).

Poll GET `/api/v1/sql/schema/<id>` for phase, rows and logical bytes.
A 202 without progress can also mean the ID is unknown or evicted. The
last eight outcomes are volatile. A 200 response includes the outcome and,
when available, validation counts and up to 20 offending rowids with bounded
previews. Keep those responses private. POST `{"action":"cancel","id":"…"}`
to the schema endpoint with the same SQL headers. A 202 requests cancellation,
a 409 means cancellation is unavailable. Check the terminal outcome before
taking further action. After a lost response or restart verify the schema
and data independently before submitting any new change.

Recent operations with `validationAvailable` link to the protected job
result. The summary contains no row previews. A rebuild limit can include
a `reason` of `rows`, `indexedRows`, `rowBytes`, `length`, `space`,
`instructions`, `slice` or `deadline`. These describe the stopped job.
The 512-row ceiling applies only to definition rebuilds with an explicit
index or a proposed UNIQUE group. It does not limit ordinary SQL indexing.
Revalidate requests a new preview and requires fresh confirmation. Neither
preview nor revalidation extends a previous Force authorization.

### CSV preview

Linux Atari PC builds with `FN_ENABLE_DATABASE=ON` offer CSV preview at
`/sql-admin` when managed storage is active. The service checks storage
again at upload time. It needs an owner-only directory (0700), 16 MiB
free in addition to the file, Linux anonymous temporary files, directory
locking and access to its own descriptors under `/proc/self/fd`. It leaves
an empty private `.csv-preview` directory. No CSV import or export is
available. The preview thread never opens a database.

Use the device session and same-origin policy above. Under
`/api/v1/sql/transfer/`, POST JSON up to 2048 bytes unless noted below.
Send no query parameters, content encoding or transfer encoding. Limit
headers to 4096 bytes, with fewer than 30 distinct fields. All operations
after begin use the returned 32-digit hex ID in `X-FujiNet-Upload`. Keep
it private. An open device still allows any reachable client to begin an
upload. A session or SQL settings change can invalidate the ID.

1. POST `begin` with `{"name":"sample.csv","size":123}`. The name is
   display metadata up to 128 UTF-8 bytes. Size must be positive and at
   most the effective CSV upload limit. Set `csvMiB` in SQL Administration
   to a whole number from 1 to 512. The default is 256 MiB. Older settings
   files use this default. An older client omitting the field preserves
   the saved limit. A custom limit uses FN-SQL-2 on disk. Set it back to
   256 before moving a settings file to firmware supporting only FN-SQL-1.
   Upload capacity does not imply database import support.
   Only one transfer may be active. A 503 with `admitted:false` and
   `reason:"busy"` means the monitor had no current snapshot. Retry later.
   A lost response is ambiguous. Never start a new upload automatically.
2. GET `status` for the phase, reason, received and total bytes,
   remaining idle seconds and latest result. A POST 202 acknowledges
   submission. Wait for `receiving` and check `received` before advancing.
3. POST `chunk` as `application/octet-stream` with `X-FujiNet-Offset` in
   decimal and exact Content-Length. Send 4096 bytes except the final
   remainder. Aligned replays must match the stored bytes exactly. Changed
   replays fail the transfer. The server rejects gaps and partial overlaps.
4. POST `finalize` with `{}` at the exact length. Wait for `ready`. The
   service syncs, closes its writer and verifies the SHA-256 digest on a
   read-only descriptor. It checks again before returning a preview.
5. POST `preview` with e.g.
   `{"encoding":"utf8","header":true,"delimiter":"auto","nullTokens":[""]}`.
   Other encodings are `latin1` and `cp1252`. Choose tab or a printable
   ASCII separator other than double quote. Automatic suggestion examines
   up to 64 KiB and flags ambiguity. Up to eight exact unquoted NULL
   tokens of 32 UTF-8 bytes each are supported. Wait for `result`.
   Check its error before interpreting any sample. A successful scan
   checks CSV structure throughout, infers from up to 100 data rows
   and shows up to ten rows with 80 UTF-8 bytes per cell. Suggestions
   do not validate a destination. Another preview replaces this result.
6. POST `cancel` with `{}` to release. Cancellation can remain pending
   during disk I/O. Idle transfers expire after five minutes and all
   transfers expire after two hours. Polling does not extend either
   limit. Reloading requires a new selection. Restart discards the file.

Run `python3 -B tests/sql_transfer.py DIST --large --browser` and
`python3 -B tests/sql_transfer_storage.py DIST` on Linux. The browser test
requires Playwright Chromium. Set `CSV_LARGE=1` to exercise the browser
with 16 MiB. Use `python3 -B tests/sql_upload_limit.py DIST --full` for
the 256 MiB streaming check and custom limits. Use disposable data only.
