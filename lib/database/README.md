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
with either or both of these environment variables set to existing files.

- `FUJINET_DEMO_DB` enables the fixed read-only query of message from test where id = 1.
- `FUJINET_CONSOLE_DB` enables the interactive console. The default is read-only.

Use only disposable data. Writes require `FUJINET_CONSOLE_WRITES=disposable` and an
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
