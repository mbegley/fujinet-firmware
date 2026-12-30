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
private network. Anyone with access can see logical names and configuration,
and plain HTTP does not protect credentials in transit. SQL responses use
`Cache-Control: no-store` and omit the wildcard origin header.

The JSON fields `compiled` and `state` distinguish disabled, unconfigured
and running (200), busy (202, retry later) and stopped (503). A running
service supplies local policy, effective limits if Q is enabled, catalog
status and a list of logical names, sources and access modes. See the
[database service](../database/README.md) for listing limits. There is no
browser SQL or modification endpoint.

Run `python3 tests/sql_status.py /path/to/on/dist /path/to/off/dist`
with fresh Atari PC builds. Add `--browser` for the optional Node Playwright
Chromium checks. The tests use temporary configs, loopback and disposable
passwords. Use only the Python launcher to run the browser checks.
