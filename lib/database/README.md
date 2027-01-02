# lib/database

Experimental SQLite services for the optional Atari PC device at $79, unit 1.

## How it fits

The [SIO adapter](../device/sio/) exchanges bounded requests and replies with one
worker. Only that worker opens databases and materializes snapshots. The v0 fixture
and v1 console have independent connections and commands. Use one trusted client on a
private bus. Neither service authenticates requests.

## Build

Run `./build.sh -p ATARI -g -- -DFN_ENABLE_DATABASE=ON` to include the adapter,
[SQLite](../sqlite/) and database tests. The CMake option defaults to OFF and
persists in the build cache. ESP-IDF excludes these services.

## Notes

Keep all database and temporary files outside web and SD export directories. Start
with one or both of these variables set to existing files, or use the query-only options below.

- `FUJINET_DEMO_DB` enables the fixed read-only query of message from test where id = 1.
- `FUJINET_CONSOLE_DB` enables the interactive console. The default is read-only.

Use only disposable data. Console writes require `FUJINET_CONSOLE_WRITES=disposable` and an
absolute console path ending in books-demo.db. An optional `FUJINET_CONSOLE_ROOT`
enables named files inside a dedicated canonical directory with owner-only access.
Use a private local filesystem with no concurrent modifications from other processes.
The manager accepts only its own file naming scheme and SQLite application marker.

The v1 session serves indexed pages of its last outcome. Retransmit the identical
operation ID and bytes after a lost reply. A reset invalidates handles, discards
snapshots and rolls back open transactions. Reconcile uncertain commits before
resubmitting after reset. The spool quota does not cap SQLite internal allocations.

Console edits are local to a snapshot. The PC build enables SQLite column-origin
metadata. For direct projections from one table or a simple two-table inner join,
the service tracks one integer key per source without exposing extra columns.
Joined saves recheck the relationship, merge changes to shared records and refresh
matching rows in the same snapshot only after commit. Each snapshot limits
its in-memory overlay to 256 KiB of encoded payload in addition to the file spool, key vector and container overhead.
A save checks the previous projected values under a write lock and commits only
dirty fields. A failed save retains pending edits. Finish explicit transactions
before saving and repeat the query after changing the schema.

## Query service

The PC operator can set these optional decimal limits before startup.

|Variable|Default|Range|
|---|---:|---:|
|FUJINET_QUERY_MAX_ROWS|4096|1–32768|
|FUJINET_QUERY_MAX_COLUMNS|16|1–32|

Unset means default. Empty, signed, padded with whitespace, malformed or out-of-range input disables the query service and logs a diagnostic. Restart to change either setting. Neither grants access. Profile 1 clients discover the effective limits through META 7,1 and 7,2. SQL Manager has independent limits.

A result must still fit the existing byte and time budgets. A candidate gets at most 1 MiB including its spool index, metadata and retained source identity. The old snapshot remains charged during replacement. The shared Q limit is 2 MiB. These charges do not measure available memory or disk space. Each value remains limited to 4096 bytes and each encoded row to 8192 bytes. Use at most 16 targets per EDITFIELDS and 16 SQL parameter slots regardless of width.

The same PC configuration that enables the console exposes the configured file as
`books` to one wire 3.0 host with eight independent slots. Optionally set
`FUJINET_QUERY_ARCHIVE_DB` to an absolute path for a second alias, `archive`.
Logical names ignore ASCII case. File paths keep their original spelling.
A managed name collision blocks that alias at OPEN. Connections default to read-only,
including when the console enables writes. Only configure files suitable for disclosure
to all clients on a trusted private bus.

Writes to the books alias require a separate `FUJINET_QUERY_WRITES=disposable` opt-in
and a confirmed OPEN (10, capability $0200) without the read-only flag. Only
the books alias can write, using an existing canonical absolute books-demo.db
regular file with one hard link. Use a private owner-controlled directory.
Ordinary OPEN (2) and archive always stay read-only. CONFIG cannot elevate
access. The connection enforces foreign keys, defensive mode and a 2048-page
main database limit. Allow separate space for journals and temporary files.

On a private POSIX catalog root, set `FUJINET_QUERY_MANAGED=1` to allow
managed reads and listing. `FUJINET_QUERY_CATALOG=1` grants create and drop.
`FUJINET_QUERY_MANAGED_WRITES=1` grants restricted SQL writes on existing managed
files. Each grant includes managed reads and uses `FUJINET_CONSOLE_ROOT` even
without a configured console. Neither grants the other or changes alias access.
Use a dedicated canonical absolute directory owned by the process user, mode
0700, outside exported trees. The service never creates the directory. The names
books, archive and demo are reserved. A selected database or retained console
object prevents deletion on either interface. Do not modify catalog files from
another process. `FUJINET_QUERY_ERRORS=1` enables discovery and failed-open
diagnostics without any database. All these settings default to off.

Capabilities $2000, $4000 and $8000 expose managed names, catalog commands and
resource/feature metadata. New clients set the wire-only bit $80 in the first
byte of a confirmed OPEN followed by NUL and the name. This bit grants no
permission. The catalog accepts LIST DATABASES, CREATE DATABASE name and
DROP DATABASE name CONFIRM name. Read-only system discovery uses META 7 and 8.

T23 and T24 support asynchronous direct SQL on ordinary slots with flag 4.
Confirm each async terminal and each writable EXECUTE with K action 1 before
sending another operation on that slot. T24 adds cooperative cancellation
(feature 43). Send K action 2 with the same 20-byte identity and zero padding.
It requests a stop without acknowledging the result. A completed statement
can win. Check U for the actual outcome and transaction state before confirming.
Cancelled SQL reports state 4, service error 5 and outcome 3. An interrupted
write can roll back an entire transaction. A cancelled read preserves the old
snapshot. The single worker can delay cancellation behind another slot.

Retry only identical bytes under the original
identity. Unrecoverable confirmation loss requires independent reconciliation.
The replay cache is volatile. Reset can race a commit. CLOSE and expiry release
uncommitted transactions without committing them. Only row results replace a
snapshot. Use a fresh SELECT to see changes. No RETURNING or batches.

Wire 3.0 requires profile 1 (feature bits 0–37, eight slots, 256-byte
frames with 224 payload bytes). H with AUX 1 reads 32 bytes under the
service lock, even during worker activity. It observes the challenge without
reserving a lane, changing session state or extending any deadline.
The reply starts with QD, 3, 0, eight challenge bytes and 1, 32, 1, 0,
followed by 16 zeros. On refusal (including old AUX 0), the challenge is
zero, the last two header bytes are 0, 1 and the tail is padded ASCII.

Probe again before first use. A fresh T START requires the current challenge,
control slot 8, generation and offset zero, sequence 1, both fragment flags
and exactly four little-endian 16-bit values. The first selects profile 1.
The other three report client major, minor and patch through META 8,5.
All eight bytes must match on replay. The worker replaces the prior session
and rolls back open transactions even if the client misses the U reply or
the following OPEN fails. Check the challenge echo and new session in U.
Upgrade the service before using a new client version.

Discovery and request exchange use H/T/U/Y/K. The service worker owns the query
connections and typed snapshots. Each slot publishes one row at a time,
as CSV or individual EOL-delimited fields. A temporary selection can have
one additional row for replay. Named selectors use sqlite3_stricmp against
full result labels. Ambiguous names require an ordinal or distinct alias.
Hosts with capability $08 can send POSITION (7) with a one-based u32le
record number. This reads the immutable snapshot without reissuing SQL.
A failed replacement preserves the old row. Snapshot admission counts payload,
index and metadata against 1 MiB per candidate and 2 MiB shared across all slots
including replacements. The console retains 4 MiB within a combined 6 MiB.
SQLite working memory and bounded transfer buffers are separate.

Capability $80 enables read-only metadata (69). $0100 enables text configuration
(70). The host supplies the logical row, delivered byte count and boundary flags.
The worker measures visible fields in the snapshot using the same renderer as
ordinary reads. Inspection and configuration reads use the temporary selection
buffer. Changing modes replaces an active row only after rendering succeeds.
A new SELECT resets projection and retains the channel's read-only configuration.

`FUJINET_QUERY_IDLE_MINUTES` and `FUJINET_QUERY_UPLOAD_MINUTES` accept positive
decimal minutes up to 65535. Defaults are 60 and 5. An incomplete server upload
or active transaction uses the shorter interval. These settings leave legacy clients unchanged.

### Web status

The Atari PC WebUI can request a read-only summary of the existing service.
Registration publishes a weak reference to a monitor. The SIO device retains
ownership of the service. Shutdown clears the snapshot and marks the monitor
stopped, including for readers that still hold it.

The HTTP thread tries the monitor lock once. Requests share one pending refresh
and reuse results for up to one second. The worker handles protocol work and
expiry first and releases the service lock during catalog inspection. A status
request does not open a Q channel or refresh a lease.

The listing includes configured aliases and up to 16 eligible managed names.
The web probe checks a private root with at most 128 directory entries and
omits WAL-format databases to avoid creating shared-memory files. An incomplete
scan returns no managed names. Permissions describe policy for new local opens.
A listed alias does not guarantee a successful SQLite open or a grant to an
existing session. The summary excludes paths, rows and live transaction state.

### Persistent administration on Linux

The PC device owner starts one worker even before SQL is enabled. It registers
no SIO device in that state. The selected config path determines the companion
file (`test.ini.sql` for `-c test.ini`). Keep that config and its directory
private, writable by the operator and outside all exported trees. Use one
process per config. No file is created by reading status. Keep the companion
with the INI. Removing it restores legacy startup behavior.

The versioned file contains settings, a revision, at most 16 named policies
and a checksum for accidental corruption. Saving writes a private exclusive
`.new` file, syncs, closes and verifies it, rechecks the previous revision,
renames it and syncs the directory. Failure before replacement preserves the
old configuration and edits. On an uncertain result stop application work,
inspect the file and reconcile changes before restart. A leftover staging
file prevents writes until the operator checks it with the service stopped.
Do not delete a damaged policy to clear an error.

Use an existing absolute private directory with no symlinks outside data
and SD. Settings default to service off, no managed grants, 4096 rows,
16 columns and 60/5 minutes idle/upload. The UI accepts up to 32768 rows,
32 columns and 65535 minutes. Upload is capped at idle. Existing startup
environment variables override corresponding settings. Explicit paths and
grants can start the service even with the saved switch off. Review the
effective values before restarting. Enabling or changing root requires a
manual restart. No files move. A pending disable fences application work.
A pending root change pauses catalog access while aliases remain separate.

Policies limit managed Q and SQL Manager access. Q managed read, write
and catalog grants are separate from the SQL Manager disposable-write gate.
New files and existing files without a rule inherit the existing gates.
Explicit rules bind to the Linux file device, inode and birth time.
A changed identity fails closed. Filesystems without birth time cannot
receive new rules. Do not replace files externally. Existing catalog
creation refreshes a previous identity after successful creation.
No application schema holds policy metadata.

A reduction preserves clean Q results on read-only handles. A disabled
connection, or a forced discard of staged Q work, requires reopening.
Increases require an explicit open for write access. An accepted change
does not commit or save another client's work. Resolve unconfirmed outcomes
before retrying. Snapshot quotas remain fixed.

### Managed catalog changes on Linux PC

Use an existing private directory on local storage outside the served
and SD trees. Keep the config and its parent private. The service must
be the sole writer. Never open databases with external tools while it
runs. SQLite locks cannot protect the interval between closing the last
connection and changing the directory entry.

The worker publishes bounded summaries. Size covers the main file only.
Ordinary tables exclude sqlite_ names, views, virtual and shadow tables.
Virtual schemas have a null count because absent modules can hide shadow table types. Unknown values are null. A partial scan cannot establish absence.
Management requires an active, safe catalog with no pending restart.
Aliases are excluded. Even a clean open blocks rename or deletion unless
the operator confirms affected cleanup. Check for lost work even if a
subsequent disk operation fails.

The private FN-SQL-1 settings file keeps its format. A transient
`.sql.intent` beside it binds the operation to the original revision,
settings checksums, root, names and file identity. Create initializes an
exclusive staging file. Rename preserves the rule and drop stages the
file for removal. After syncing the intent and parent, a no-replace
rename and directory sync precede settings replacement. Cleanup removes
the staged deletion before retiring the intent. Recreating a retired name
starts with the default application gates. Keep backups separately.

Startup can abandon an unmoved operation or complete a proven move.
On ambiguous identity, incomplete records or unexpected staging files,
stop the service, preserve the directory and all companion files together
and inspect against a known good backup. Deleting the intent or resetting
settings can lose policy or data.

Run the Linux recovery test from the source root with an enabled Debug
build in $W/ON and Bash. It injects errors only in the test executable.

```bash
g++ -std=c++20 -Ilib/database -Iinclude -Ilib/sqlite tests/SqlRecoveryTests.cpp "$W/ON/lib/database/libfuji_database.a" "$W/ON/lib/sqlite/libfuji_sqlite.a" -Wl,--wrap={fsync,rename,renameat2,unlink,unlinkat,write,statx,sqlite3_exec} -o "$W/recovery"
"$W/recovery"
```

### Direct schema changes on Atari PC

The administration worker inspects one managed database at a time. It uses
read-only SQLite metadata queries and never samples application rows.
Ordinary objects named with the `pragma_` prefix could shadow SQLite's
metadata functions, so those databases are unavailable here. Inspection
accepts main files up to 8 MiB and returns at most 64 KiB of detail.
The schema description allows 64 tables or views and 1024 columns in total.
Virtual tables, views, triggers, generated columns and expression or
partial indexes can prevent editing. Dependencies can also prevent a
rename or drop. Remove independent named indexes before dropping a table.

Preview prepares one generated statement. Apply rechecks file identity,
schema version, metadata and dependencies under BEGIN IMMEDIATE. Foreign
keys are enabled and checked before commit. Input files over 1 MiB are
ineligible for changes. SQLite gets a 512-page ceiling, a 16 KiB page
size limit for apply, and progress checks at 100-instruction intervals
with a 250 ms budget. Blocking storage calls may take longer. A failed
constraint or interrupted operation rolls back. For an uncertain outcome,
inspect the actual schema before attempting another change.

Clean materialized results stay readable. Save checks source identity
and schema generation, and console results from rolled-back transactions
can lose save eligibility. Query again to edit current data. Resolve
unconfirmed writes before administration. Forcing a conflict discards
affected edits and uploads and rolls back affected transactions even if
the schema change subsequently fails. Schedule changes between client
operations because other databases share the worker and admission fence.

### Editing a table definition on Atari PC

On a managed database, Edit definition submits a single proposed replacement.
Column names and order stay fixed. The original CREATE statement must match
the structured generator exactly. Supported changes include affinity, literal
defaults, required fields, a comparison per column, one UNIQUE group and an
INTEGER primary key matching existing rowids. Defaults only affect future
inserts. Independent tables can coexist. Foreign keys involving the target,
views, triggers, virtual tables and unrecognized definitions prevent rebuilding.
One canonical single-column ASC or DESC index can be recreated.

Validation opens main read-only and inserts into a temporary table. Apply
validates again inside BEGIN IMMEDIATE, checks copied values after affinity,
replaces the table, restores the index and checks integrity and foreign keys
before commit. Both passes preserve NULL where permitted. Unchanged columns
and NUMERIC retain exact storage classes and values. Integer conversion
requires exact range and representation. Text conversions use canonical
decimal integers and round-trip finite doubles with a decimal point or
exponent. Alternate spellings and conversions between text and blobs fail.
No Force option can bypass these checks.

Use local, private, rollback-journal storage with 4096-byte pages and at
least 8 MiB available. The source limit is 256 KiB. Each replacement or
temporary database has a 256-page ceiling. Allow up to eight columns and
4096 logical bytes including rowid per record. The row limit is 4096,
reduced to 512 with an explicit index or destination UNIQUE group.
The worker services other clients every 16 rows. Its 25 ms slice, ten
second job deadline and estimated two million VM instructions are cooperative.
Commit, rollback and storage stalls can delay other clients.

### Testing a bounded table rebuild

The Linux test executable
can require an existing nullable column on a narrowly supported table.
It uses the same worker, administration mailbox and conflict checks.
The fixture accepts only a dedicated managed database with one canonical
rowid table, up to eight columns, an optional INTEGER primary key and
at most one supported single-column index. It refuses unsupported clauses,
NULL in the target column and data that cannot be copied exactly.

From the repository root, use a Debug Atari PC ON build created with
the Unix Makefiles generator and a new, empty output directory.

```sh
bash tests/sql_rebuild_build.sh "$build" "$scratch"
python3 -B tests/sql_rebuild.py "$scratch"
```

The separate test link includes a local controller and fault injection.
Use disposable fixtures only. The proof copies and verifies 16 rows per
batch under BEGIN IMMEDIATE. The limits are 4096 rows without an explicit
index or 512 with one, 4096 logical bytes per row including rowid, and
256 KiB of input with 4096-byte pages. Other clients can progress between
batches. A synchronous commit or a stalled device can still delay them.

### CSV reader and value rules on Atari PC

The enabled build includes a library and a standalone CTest named
`csv_tests`. The [Linux CSV preview](../http/README.md#csv-preview) uses the reader and sample inference without opening SQLite.

Feed `Csv::Reader` byte chunks, check every returned error and call
`finish()` only at verified EOF. The synchronous callback borrows one
row until it returns. Copy any values needed later. Offsets count source
bytes from zero. Lines and records start at one. For a parse error use
`position()` for the detection point. UTF-8 validation happens at field
boundaries. Treat all earlier rows as provisional until finish succeeds.

Choose UTF-8, Windows-1252 or Latin-1 explicitly. Only an initial UTF-8
BOM is skipped. The delimiter is tab or printable ASCII except double
quote. Quotes must enclose a whole field. Double a quote to escape it.
CR, LF and CRLF end records outside quotes and are preserved inside.
A blank line yields one empty field. A trailing delimiter adds an empty
field. Empty input has no records. Reject NUL, malformed text, undefined
Windows-1252 bytes, quote errors and inconsistent widths. The reader
checks the source byte limit supplied at construction, with a 512 MiB
ceiling. The preview passes the sealed length after upload admission.
The reader limits records to 16 KiB (excluding their terminator),
fields to 4096 payload bytes before and after decoding, and width to 16.

`Import::Sample` optionally consumes a header. Its ten-row preview caps
cells at 80 UTF-8 bytes. It suggests types from up to 100 data records.
Pass the same unquoted NULL tokens to sampling and conversion. A sample
does not validate later rows. Check every field using the approved rule.

`Import::convert` applies exact unquoted NULL tokens (default empty),
optional ASCII whitespace trim and ASCII case change, then optional
exact NULL mappings including quoted values. Each list allows eight
tokens of up to 64 bytes. Other text stays intact. Integers use signed
decimal without padding, plus sign or negative zero unless explicit
padding normalization allows leading zeros and negative zero. REAL
accepts a decimal point or exponent and finite binary64 precision.
Integer spellings must be exactly representable. Decimal comma mode
rejects periods. Dates require DD/MM/YYYY or MM/DD/YYYY and emit ISO
text. Boolean pairs are lowercase yes/no or true/false after any case
change. Invalid conversions return a typed error.
