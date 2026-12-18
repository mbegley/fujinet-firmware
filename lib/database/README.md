# lib/database

Experimental read-only SQLite fixture for Atari SIO.

## How it fits

The optional PC adapter in [lib/device/sio/](../device/sio/) maps device $79, unit 1 to
a single ordered client. A worker owns the connection and runs only the fixed demo query.
Four buffered chunks and one replay copy keep reads bounded when the host stalls.
Use only on a trusted local bus. There is no client authentication or cross-session replay protection.

## Build

Atari PC CMake links the bundled [SQLite](../sqlite/). ESP-IDF does not enable the service.
Run `make atari-lwm` for host tests.

## Notes

Leave `FUJINET_DEMO_DB` unset for ordinary startup. Set it to the absolute path of a
prepopulated local file outside web and SD roots to opt in. Use a table named test with
integer primary key id and text column message. The fixture selects message where id = 1.
