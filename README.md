# OribusDM

**A multi-connection download manager for the PlayStation 4** — built as a native PS4
homebrew application with the OpenOrbis toolchain.

Paste a link from your phone, watch sixteen connections saturate your line, pause and
resume multi-gigabyte `.pkg` downloads without losing a byte, and drop the finished
package straight into `/data/pkg/` where GoldHEN's package installer already looks.

```
Title ID : ORBD00001
Content ID: IV0000-ORBD00001_00-ORIBUSDM00000000
Package  : OribusDM.pkg
```

![OribusDM dashboard](docs/dashboard.png)

> The screenshot is rendered by `tools/preview_ui.py`, which mirrors the exact
> layout code in `src/main.cpp` and the bundled bitmap font. It lets the dashboard
> be reviewed on a workstation without a console.

---

## Features

### IDM-style download engine (`src/idm_engine.cpp`)

* **Probe first** — an HTTP `HEAD` request reads `Content-Length`,
  `Accept-Ranges: bytes` and `Content-Disposition`. Servers that reject `HEAD` (or
  omit `Accept-Ranges`) are verified with a real `Range: bytes=0-0` request, so
  segmented downloading is only used when the server genuinely supports it.
* **Sixteen parallel connections** — the file is split into up to sixteen byte ranges
  and written concurrently into a pre-allocated file with positional, 256 KiB-batched
  `pwrite()` calls, so there is no seeking and no lock contention.
* **Clean fallback** — files under 1 MiB, servers without range support, and
  chunked responses without a length all fall back to a single stream.
* **Pause / resume that survives reboots** — chunk offsets are flushed to a
  `<file>.state` sidecar every two seconds and on pause/exit. Interrupted downloads
  are rediscovered at startup and offered as paused jobs.
* **Live telemetry** — smoothed MB/s per job, aggregate speed, ETA, progress bars
  and per-chunk retry with exponential back-off (six attempts per chunk).
* **Destination** — `/data/pkg/` by default (immediately visible to GoldHEN's
  package installer), with a one-button toggle to `/mnt/usb0/`.
* **Toast notifications** — `sceKernelSendNotificationRequest` on completion,
  extraction, and when the web server queues new links.

### Phone / PC "paste link" server (`src/web_paste_server.cpp`)

* Tiny POSIX-socket HTTP/1.1 server on **port 8080**, no external dependencies.
* The dashboard shows the console address (`http://192.168.1.50:8080`) in the
  header so you can bookmark it once.
* Mobile-first dark UI: paste one or more direct URLs, tap **Download on PS4**,
  watch the queue update live (polled every 2 s).
* `POST /api/add` accepts JSON (`{"urls":[...]}`), a form (`url=...&url=...`) or a
  raw paste — every `http(s)://` URL in the body is queued.
* `GET /api/status` returns the queue as JSON; `GET /api/health` is available for
  uptime checks.

### Console UI (`src/main.cpp`, `src/ui.cpp`)

* 1080p software-rendered dashboard on `sceVideoOut` with a generated 9×15 bitmap
  font (`tools/gen_font.py`) — no SDL, no freetype.
* DualShock 4 navigation, live storage figures for `/data/pkg` and `/mnt/usb0`,
  per-job details and a rolling activity log.
* **System keyboard** via `sceImeDialogInit` (URL keyboard, `Go` button) plus a
  built-in on-screen keyboard as a guaranteed fallback. The IME library is loaded
  and resolved at runtime, so a console without it simply uses the built-in
  keyboard instead of failing to start.

### ZIP extraction (`src/archive_extractor.cpp`, `include/miniz.h`)

* Streaming extraction with the vendored single-header miniz (public domain), so a
  20 GB archive never has to fit in RAM.
* Zip-slip protection: absolute paths, `..` components and drive letters are
  skipped; oversized or corrupted entries are reported, not silently dropped.
* Automatic extraction after a `.zip` download (toggleable), plus manual
  extraction of any completed archive with **SQUARE**.

### Built-in URL keyboard

When the system IME dialog is unavailable (some firmware/JB combinations), OribusDM
falls back to this controller-driven keyboard:

![On-screen keyboard](docs/dashboard_keyboard.png)

---

## Controls

| Button | Action |
| --- | --- |
| D-Pad Up / Down | Select a download |
| Cross | Pause / resume the selected job |
| Circle | Cancel the selected job — or, for paused/failed/completed jobs, arm a second press that deletes the file from disk |
| Square | Extract the selected `.zip` (completed jobs only) |
| Triangle | Switch save location between `/data/pkg/` and `/mnt/usb0/` (Files view: rescan) |
| L2 | Toggle the main panel between **Downloads** and **Saved Files** |
| L3 | Toggle auto-extract |
| L1 / R1 | Pause all / resume all |
| L2 / R2 | Toggle auto-extract / clear finished jobs |
| OPTIONS | Type a URL with the PS4 system keyboard |
| TOUCH PAD | Open the built-in on-screen keyboard |

Built-in keyboard: D-Pad to move, **Cross** to type, **Circle** to backspace,
**R1** to queue, **OPTIONS** to close.

---

## Building

### Requirements

* macOS 13+ on Apple silicon or Intel (Linux works as well), **native only — no
  Docker or virtual machines required**
* Homebrew LLVM and LLD:
  ```bash
  brew install llvm lld
  ```
* The OpenOrbis PS4 toolchain (≈160 MB, includes `PkgTool.Core`, `create-gp4`,
  `create-fself-macos` and the PS4 `libc`/`libkernel` stubs):
  ```bash
  curl -L -o /tmp/toolchain.tar.gz \
    https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain/releases/download/v0.5.4/toolchain-llvm-18.tar.gz
  mkdir -p "$HOME/OpenOrbis"
  tar -xzf /tmp/toolchain.tar.gz -C /tmp
  cp -R /tmp/OpenOrbis/PS4Toolchain/. "$HOME/OpenOrbis/"
  xattr -rd com.apple.quarantine "$HOME/OpenOrbis"
  export OO_PS4_TOOLCHAIN="$HOME/OpenOrbis"
  ```
* Rosetta 2 is required on Apple silicon because the macOS builds of
  `PkgTool.Core`, `create-gp4` and `create-fself-macos` are x86_64 binaries:
  ```bash
  softwareupdate --install-rosetta --agree-to-license
  ```

The `Makefile` finds the toolchain automatically (default `~/OpenOrbis`, or
`$OO_PS4_TOOLCHAIN`) and locates `clang++`/`ld.lld` in `/opt/homebrew/opt/llvm`,
`/usr/local/opt/llvm`, or `$PATH`.

### Build

```bash
cd ~/Desktop/OribusDM
make env      # prints the detected toolchain, compiler and linker
make          # produces OribusDM.pkg
```

Expected output:

```
==> compiling src/archive_extractor.cpp
==> compiling src/http_client.cpp
...
==> linking build/OribusDM.elf
==> creating eboot.bin
==> writing sce_sys/param.sfo
==> generating pkg.gp4
==> packaging OribusDM.pkg
==> OribusDM.pkg built: 6.3M
```

Useful targets:

| Target | Description |
| --- | --- |
| `make env` | Print the resolved toolchain paths |
| `make assets` | Regenerate `icon0.png`, `pic1.png`, `pic0.png` |

The splash images (`pic1.png` / `pic0.png`) are generated by
`tools/gen_assets.py`, which measures the rendered ink of the wordmark, grows the
type to the largest size that still fits, and centres the whole lockup (title,
subtitle and accent rule) on the frame. A change to the generator regenerates all
three images, and the script asserts at least **15% safe-area padding on every
edge** (19.4% horizontal / 38.1% vertical in the current art) plus sub-pixel
centring, so TV overscan cannot clip or crowd the title.
| `make font` | Regenerate `include/font8x8.hpp` |
| `make clean` | Remove `build/`, `eboot.bin` and `pkg.gp4` |
| `make distclean` | Also remove the generated `.pkg` and `param.sfo` |

### Verification performed by `make`

1. `clang++ --target=x86_64-pc-freebsd12-elf` compiles every source file with
   `-Wall -Wextra`.
2. `ld.lld` links a PIE ELF importing only `libkernel`, `libSceVideoOut`,
   `libSceSysmodule`, `libScePad`, `libSceUserService`, `libSceNet`,
   `libSceNetCtl`, `libSceSsl`, `libSceHttp` and `libSceImeDialog`.
3. `create-fself-macos` builds `eboot.bin` (paid `0x3800000000000011`).
4. `PkgTool.Core` writes the SFO, builds the inner/outer PFS and encrypts the
   package; the Makefile renames the content-id output to `OribusDM.pkg`.

Re-validate at any time:

```bash
~/OpenOrbis/bin/macos/PkgTool.Core pkg_validate OribusDM.pkg
~/OpenOrbis/bin/macos/PkgTool.Core sfo_listentries sce_sys/param.sfo
```

### Host-side logic tests

The download-state codec, HTTP header/redirect parsing, URL handling and the ZIP
extractor are compiled and exercised on the workstation:

```bash
/usr/bin/clang++ -std=c++17 -O1 -Iinclude -DORIBUS_HOST_BUILD \
    tools/host_test.cpp src/oribus.cpp src/archive_extractor.cpp \
    src/file_manager.cpp -o /tmp/oribus_host_test
/tmp/oribus_host_test /path/to/test.zip
```

---

## Installing on a PS4

1. Copy `OribusDM.pkg` to a USB drive (FAT32/exFAT) or to `/data/pkg/` over FTP.
2. On the console, open **GoldHEN → Package Installer** (or *Settings → Debug
   Settings → Game → Install Package*), select `OribusDM.pkg` and install it.
3. Launch **OribusDM** from the home screen.

The application is a homebrew PKG (`APP_TYPE` = 1, category `gd`), so it installs
alongside retail titles and needs a JB-enabled console (GoldHEN or equivalent) to
run.

---

## Using it

1. The dashboard header shows `http://<your-ip>:8080`.
2. On a phone or PC on the same network, open that address, paste one or more
   direct links and tap **Download on PS4**.
3. Downloads start immediately, sixteen connections each (fewer if the host
   throttles them — see *Throughput tuning*).
4. Finished `.pkg` files land in `/data/pkg/` — open GoldHEN's package installer
   and they are already listed.

Prefer doing it on the console? Press **OPTIONS** and paste/type the URL with the
system keyboard.

---

## Project layout

```
OribusDM/
├── Makefile                 # OpenOrbis build (macOS + Linux)
├── include/
│   ├── archive_extractor.hpp
│   ├── download_state.hpp   # ".state" sidecar codec (host-testable)
│   ├── font8x8.hpp          # generated 9x15 bitmap font
│   ├── http_client.hpp
│   ├── http_util.hpp        # header/redirect helpers (host-testable)
│   ├── idm_engine.hpp
│   ├── miniz.h              # vendored single-header ZIP reader
│   ├── oribus.hpp
│   ├── ui.hpp
│   └── web_paste_server.hpp
├── src/
│   ├── archive_extractor.cpp
│   ├── http_client.cpp
│   ├── idm_engine.cpp
│   ├── main.cpp
│   ├── oribus.cpp
│   ├── ui.cpp
│   └── web_paste_server.cpp
├── sce_sys/                 # icon0.png, pic1.png, pic0.png, param.sfo, about/
├── sce_module/              # libc.prx + libSceFios2.prx shipped with the PKG
├── tools/                   # font/asset generators, host tests, UI preview
└── docs/                    # dashboard screenshots
```

---

## Design notes

### Why the console HTTP stack instead of libcurl?

OpenOrbis does not ship a PS4 build of libcurl, and cross-compiling curl plus a TLS
backend would add an OpenSSL/mbedTLS dependency and megabytes of code. The PS4
firmware already contains a complete HTTP client with TLS, keep-alive and the Sony
trust store (`libSceHttp` + `libSceSsl` + `libSceNet`). OribusDM uses it directly:
requests are issued the same way `curl_easy_setopt(CURLOPT_RANGE)` would be, sixteen
`Range: bytes=start-end` requests in parallel, each streamed into `pwrite()` at its
own offset. Redirects (301/302/303/307/308, including relative and protocol-relative
`Location` headers) are followed manually so the final URL and filename are known.

### Resume file format

```
ORIBUSDM-STATE 1
url=https://example.com/game.pkg
file=game.pkg
size=42949672960
ranged=1
conns=16
chunk0=2684354560
chunk1=2684354560
...
```

The file is written next to the partial download as `game.pkg.state`. On resume the
total size and connection count must match exactly, otherwise the offsets are
discarded and the file restarts from zero — a corrupt state file can never produce a
corrupt download. Deleting the `.state` file is a safe way to force a restart. A
sidecar from v1.0.11 (`conns=8`) or v1.0.12 (`conns=12`) is honoured on its own
boundaries, so upgrading does not discard in-flight progress.

### Error handling

* Per-chunk failures retry six times with back-off before the job fails (offsets are
  preserved, so a later **resume** continues where it stopped).
* If the server ignores a resume `Range` on a single-stream download, the file is
  truncated and restarted instead of appending garbage.
* Free-space is checked against the probed size (plus 32 MiB headroom) before a
  single byte is written.
* Cancelling unlinks the partial file and its state file.

---

## Troubleshooting a crash (CE-34878-0)

The application writes a boot trace to **`/data/OribusDM_boot.log`** starting with the
very first instruction of `main()`, flushed after every line. If the app ever dies
during startup, the last line of that file names the call that killed it.

Fetch it over FTP (or from GoldHEN's FTP server) and look at the tail:

| Last line in `/data/OribusDM_boot.log` | Meaning |
| --- | --- |
| *(file does not exist)* | `main()` never ran - the eboot failed to load, usually a missing import or a bad package |
| `[n] sceVideoOutOpen rc=0x... FAILED` | Video output refused the request (TV/HDMI state, another app holding the display) |
| `[n] sceKernelAllocateDirectMemory ... FAILED` | Not enough direct memory - close other apps and retry |
| `[n] sceVideoOutRegisterBuffers ... FAILED` | Framebuffer rejected (pitch/size); the log records the attribute and allocation size |
| `[n] sceNetPoolCreate / sceSslInit / sceHttpInit ... FAILED` | Network stack unavailable; the dashboard still starts with a red banner and downloads disabled |
| `[n] scePadOpen ... FAILED` | No controller claimed; the app keeps polling and the web UI still works |
| `[n] first dashboard frame presented` | The UI came up; anything after this is a download/network issue, not a startup crash |
| `[n] frame N completed` | Per-frame trace for the first 12 frames (~250 ms) plus every 100th frame, so a post-startup fault can be located to the frame |
| `[!] std::terminate invoked` followed by `exception class:` / `what()` | An uncaught exception; the type and message are now demangled into the log |
| `[!] std::terminate invoked` followed by `no active exception` | A `noexcept` violation, a joinable thread being destroyed, or an explicit `terminate()` inside libc/libc++ |
| `[!] thread '...' threw ...` | A background thread raised; the process survives (each thread has an exception firewall) |

A healthy trace looks like [`docs/boot_log_example.txt`](docs/boot_log_example.txt).

Two details matter for stability on retail hardware and are worth keeping in mind
when modifying the code:

1. **Optional libraries are never linked.** `libSceNetCtl` and `libSceImeDialog` are
   optional system modules: linking their stubs makes the loader resolve those
   imports before `main()` runs, and on consoles where the module is not resident
   the whole eboot fails with CE-34878-0. The local IP is therefore obtained with a
   connected UDP socket (`libkernel` only) and the IME is resolved through
   `sceSysmoduleLoadModule` + `sceKernelLoadStartModule` + `sceKernelDlsym`.
2. **Init order is video → controller → network → engine → paste server**, with
   every non-fatal step logged and degraded gracefully (banner on screen) instead
   of aborting.

Reinstalling over an existing copy is fine: install the new `OribusDM.pkg` from
GoldHEN's package installer, which replaces the previous build.

### URL hardening and TLS on retail hardware

`libSceHttp` parses URLs with an IPv6-aware tokeniser and dereferences a null
pointer when the **path** contains a raw `[` — a real-world `.pkg` link with
`[SuperPSX.com]` in it is enough to produce CE-34878-0 inside
`sceHttpCreateConnectionWithURL()`. Every URL is therefore passed through
`sanitize_url_for_scehttp()` (`include/http_util.hpp`) which:

* preserves the scheme, authority, port, userinfo and any existing `%XX` escape,
* percent-encodes `[ ] { } | ^ \` and spaces (plus quotes, angle brackets,
  backslashes and control bytes) in the path, query and fragment,
* leaves bracketed **IPv6 literals in the authority** untouched,
* escapes a stray `%` so it cannot desynchronise the parser.

The saved filename is still derived from the original, human-readable URL, so a
download lands on disk as `[SuperPSX.com]-Game.pkg`, never as `%5B...%5D`.

HTTPS templates get an explicit `sceHttpsSetSslCallback()` (returning `0`, i.e.
continue the handshake) and `sceHttpsDisableOption()` with
`SERVER_VERIFY | CN_CHECK | NOT_AFTER_CHECK | NOT_BEFORE_CHECK | KNOWN_CA_CHECK`,
because homebrew CDNs regularly use chains the console trust store lacks and a
half-configured template can fault during the TLS handshake.

A single HTTP template is created at startup (`HttpClient::init()`), configured
once with the TLS callback and relaxed flags, and reused for every connection;
only Request and Connection handles are created per call. Beyond being what
Sony's own titles do, it keeps `sceHttpDeleteTemplate()` — the call that used to
fault during teardown — out of the per-request path entirely.

`sceHttpGetAllResponseHeaders()` returns a pointer into **libSceHttp-owned
memory**. It is copied into a `std::string` (capped at 64 KiB) and the pointer is
never freed: `free()`ing it corrupts the library heap and crashes on the next
call, which is exactly where the 401 trace stopped. Teardown calls are logged
*before* they are issued (`calling deleteRequest(...)`), so a fault can never hide
which call was in flight.

### Throughput tuning (v1.0.13)

v1.0.10/v1.0.11 are the known-good **15.9 MB/s** baseline; v1.0.12 measured
**19–20 MB/s** on retail hardware. v1.0.13 raises concurrency again and fixes the
storage accounting that could kill a large download near the end:

| Knob | ≤ v1.0.11 | v1.0.12 | v1.0.13 |
| --- | --- | --- | --- |
| Parallel ranged streams | 8 | 12 | **16** |
| Per-worker read buffer (`sceHttpReadData`) | 128 KiB heap | 256 KiB heap | *unchanged* |
| Disk write granularity | one `pwrite()` per socket read | 256 KiB batches | *unchanged* |
| Free-space source | stubbed `statvfs()` | stubbed `statvfs()` | **`statfs()`** |
| Output pre-allocation | every open, fatal on failure | *same* | **fresh files only, non-fatal** |
| `sceSslInit` / `sceHttpInit` pool | 2 MiB / 4 MiB | *unchanged* | *unchanged* |
| `sceHttpSetResponseHeaderMaxSize` | 16 KiB | *unchanged* | *unchanged* |

Why this is safe:

* **Pool headroom is unchanged and still compile-time checked.** The 16 KiB header
  limit is the only per-connection allocation taken from the 4 MiB HTTP pool, and
  `static_assert(16384 * 16 <= 4 MiB / 4)` holds with a wide margin
  (256 KiB used, 1 MiB allowed). The bigger read buffer lives in OribusDM's own
  heap, not in the pool.
* **`sceHttpSetRecvBlockSize()` is deliberately *not* raised.** It would allocate
  the block out of the HTTP pool, and 16 × 256 KiB = a full 4 MiB pool is exactly
  the starvation v1.0.9 fixed. The library keeps its default block.
* **Both buffers are heap objects.** Download workers run on 1 MiB pthread stacks;
  a 256 KiB stack array would be reckless. `std::vector<uint8_t>` owns both the
  read buffer and the per-worker write batch.
* **Progress is only recorded after bytes reach the file.** `chunk_done` advances
  when a 256 KiB batch is flushed, so the `.state` sidecar can never point past
  data still in RAM, and a pause always resumes from a real byte boundary.
* **The kernel's `SO_RCVBUF` cannot be reached for these sockets.** libSceHttp
  owns the download sockets and exposes no descriptor, so there is no safe place
  to call `sceNetSetsockopt()` on them (the paste-server sockets are separate and
  untouched). The only socket-level knob the firmware offers is
  `sceHttpSetRecvTimeOut()`, applied to the template at startup. Its return code
  is logged and **never** treated as fatal.

**Host throttling.** If a ranged stream is answered with `HTTP 429` or `503`, the
engine treats it as *"too many connections"*, not as a dead link: the job is
re-planned at roughly half the concurrency (**16 → 8 → 4 → 1**, and 12 → 6 → 3 → 1
for a job restored from a v1.0.12 map) and retried. Chunk boundaries depend on the
stream count, so the partial file is truncated rather than mis-resumed; once a
single stream is reached it cannot demote further, which bounds the loop. A 429 on
a single stream is a genuine rate limit and fails normally.

**Upgrade compatibility.** A `.state` sidecar from v1.0.11 records 8 chunk offsets
and one from v1.0.12 records 12. On restore the engine adopts that saved stream
count before planning, so an in-flight download resumes on its original
boundaries instead of being re-mapped onto 16 chunks. The host tests verify that
the 8-, 12- and 16-way layouts all tile exactly.

### Storage: free space and pre-allocation (v1.0.13)

Three separate defects made a full volume behave badly:

1. **`statvfs()` is a stub on the console.** It returns success with every counter
   zero, so the dashboard, the saved-files card and `GET /api/files` (`free`) all
   reported `0 B free` on `/data/pkg/` and `/mnt/usb0/`. `free_space()` now calls
   FreeBSD's `statfs()` under the console build and keeps `statvfs()` for
   macOS/Linux hosts. The structure lives in `<sys/statfs.h>` here, not
   `<sys/mount.h>`, and **`__ORBIS__` is not defined by this toolchain** (only
   `__FreeBSD__`), so the split is keyed on the project's `ORIBUS_HOST_BUILD`
   macro — using `__ORBIS__` would have silently left the stub in place.
2. **The free-space guard could never fire.** With `free_space()` returning 0 the
   old check (`available > 0 && ...`) was skipped, so a download started, ran for
   tens of minutes and then died with `ENOSPC`. After the probe resolves
   `Content-Length` — and only when no `.state` sidecar is resuming an
   already-allocated file — the engine now rejects the job up front:
   `Not enough free space (need 45.2 GB, only 12.1 GB free)`. The "need" figure
   includes the **64 MiB** safety margin. An unreadable free count (0) or an
   unknown size still never blocks: a false rejection is worse than a late
   `ENOSPC`, and the console has already proven it can report 0 for a mounted
   volume.
3. **Pre-allocation was applied to resumes and treated as fatal.** `ftruncate()`
   is now called **once, on a brand-new output only**, so PFS/exFAT reserve the
   full extent instead of extending the inode and zeroing sparse gaps while 16
   workers `pwrite()` into it. A resumed file is never truncated — it may already
   hold completed chunk data past the first missing byte. A filesystem that
   refuses pre-allocation is logged and the download continues, growing on
   demand (`preallocate_fd()` returns a bool; the caller never fails on it).

### Large redirect headers (GitHub Releases)

`libSceHttp` ships with a ~4 KiB response-header buffer. GitHub Releases answers
`/releases/download/...` with a 302 to `objects.githubusercontent.com` whose header
block is larger, which fails the redirect with
`0x80431073` (`SCE_HTTP_ERROR_TOO_LARGE_RESPONSE_HEADER`).

**v1.0.9 sizing.** The header buffer is allocated from the `libSceHttp` pool set up
by `sceHttpInit()`, so raising the limit without raising the pool starves the
allocator: v1.0.7 asked for 64 KiB on top of a 128 KiB pool and every
`sceHttpSendRequest()` began failing with `0x809517D5`. The working configuration is:

| Setting | Value |
| --- | --- |
| `sceSslInit` pool | **2 MiB** |
| `sceHttpInit` pool | **4 MiB** |
| `sceHttpSetResponseHeaderMaxSize` | **16 KiB** (fallback 8 KiB) |

16 KiB covers GitHub's redirect headers with room to spare while sixteen live
response-header buffers use only 256 KiB of the 4 MiB pool. The call's return
value is checked (`rc == 0` expected); on failure it retries once at 8 KiB and then
leaves the library default. A `static_assert` fails the build if a future change
lets the header buffers grow into the pool again.

> The OpenOrbis header declares `sceHttpSetResponseHeaderMaxSize()` as a
> parameterless `void` stub, so the correctly typed prototype
> (`int32_t (int32_t, size_t)`) lives in `src/sce_http_extras.cpp`, which does not
> include `<orbis/Http.h>`. The first argument is the template handle and is passed
> unchanged, so a rejected call can only leave the limit at its previous value -
> it never invalidates `tmpl`.

The error decoder turns any remaining `0x80431073` into
*"HTTP response headers too large (0x80431073)"* in the job error field.

### Three-stage probe

1. **`HEAD`** — cheap and usually enough.
2. If HEAD fails or returns **400/401/403/405/501**: **`GET` with `Range: bytes=0-0`**
   (still only headers, body dropped).
3. If the ranged probe is rejected with **400/401/403/416**: **plain `GET` without
   any `Range` header**. The status, `Content-Length` and `Content-Disposition`
   come from the response headers and the connection is closed without reading
   the body.

A successful plain-GET probe forces the job to **single-stream**, since the host
has already refused ranged access. If a host advertises ranges and then answers a
chunk request with `200 OK`, the engine notices (`range_dropped`), wipes the
partial data and **restarts once as a clean single-stream download** instead of
failing — so an over-eager `Accept-Ranges` header can never break a download.

If even the plain GET fails, the job becomes `Failed` with a specific message such
as *HTTP 401 Unauthorized - the link expired or needs a login token*, and the
dashboard keeps running.

### The paste page: request framing and browser quirks

Two things bit the `:8080` UI in v1.0.9 and are now covered by tests:

* **Requests arrive in pieces.** Chrome/Brave/Safari send the request line and
  headers in one TCP segment and the `{"urls":[...]}` body in the next. The server
  now uses `RequestFramer` (`include/http_request_framer.hpp`), which accumulates
  until the `\r\n\r\n` terminator **and** every `Content-Length` byte have
  arrived, with an 8 s deadline, a 32 KiB cap and a 3 s `SO_RCVTIMEO` so a stalled
  client cannot pin the single-threaded accept loop. Multi-packet, split-header,
  body-less GET, lower-case `content-length:` and oversized requests are all
  unit-tested.
* **`navigator.clipboard` does not exist on plain-HTTP LAN origins.** The Paste
  button no longer depends on it: it tries the API inside `try/catch`, and on
  failure or rejection focuses the textarea and shows
  *"Clipboard blocked on HTTP — press Cmd+V inside the box"*.
* **A broken script must not look like a hung server.** `window.onerror` and
  `unhandledrejection` write the message straight into the CONSOLE QUEUE box, so a
  future JS regression surfaces instead of freezing on *"Loading…"*.
* Every response carries an accurate `Content-Length`, `Connection: close` and
  `Cache-Control: no-store`, and the footer's version string is generated from
  `kAppVersion` at serve time.

### Saved files (on-console and on the web)

`[L2]` switches the main panel between the queue and a listing of the selected
save folder (`/data/pkg/` or `/mnt/usb0/`). The listing shows each file's name,
size and a `PKG`/`ZIP` badge, hides internal bookkeeping (`*.state`,
`oribusdm.log`, dotfiles, subdirectories), and marks files a live or resumable job
still owns with an **ACTIVE** lock.

`[CIRCLE]` on an unlocked file arms a two-press confirmation
(*"Press [CIRCLE] again to permanently delete …"*), then deletes the file **and**
its `<name>.state` sidecar so no ghost resume entry survives, and the free-space
readout updates immediately. `ACTIVE` files refuse deletion with an explanation.

In the Downloads view `[CIRCLE]` works the same way for **Paused**, **Failed** and
**Completed** jobs: first press arms, second press removes the job and its file
(plus sidecar). Queued/running jobs are cancelled immediately, as before.

The web UI mirrors this with a **Saved files** card below the queue, backed by:

* `GET /api/files` → `{"path", "free", "files":[{"name","size","active","package","archive"}]}`
* `POST /api/files/delete` `{"name":"..."}` → `{"ok"}` / `{"ok":false,"error"}`

Both endpoints reuse the same `file_manager` code as the console UI: names must be
a single safe path component (no `/`, `\`, `:`, `..` or control bytes), active
files are refused, and the sidecar is removed with the file.

### Refreshing an expired link (IDM-style)

Session URLs (`?token=…&expires=…`, AkiraBox-style `/download/e1/…` links) expire
while a large download is paused. Instead of starting over, the queue offers
**Refresh link** on every **Paused** or **Failed** job:

* the fresh URL (plus optional Referer/Cookie) is sent to `POST /api/refresh`
  as `{"id": <job>, "url": "<new>", "referer": "…", "cookie": "…"}`;
* the engine rewrites the URL and session headers in memory **and** in the
  `.state` sidecar, keeping every recorded chunk offset;
* the partial file is never truncated, and the job returns to the queue and
  resumes from the byte it stopped at (e.g. 584.5 MB of 10.1 GB).

Omitting the headers leaves the previously stored session intact, so a plain URL
refresh keeps the browser context that was already working. The byte-range
guarantee is covered by host tests (`test_refresh_preserves_state`).

### Session headers (Referer / Cookie)

The paste page at `http://<ps4-ip>:8080` has an optional **Referer URL** and
**Cookie header** section (DevTools → Network → copy request headers). Both are
sent on the probe **and** on every download connection, and are written to the
`.state` sidecar (percent-encoded so cookies containing `;`, `=`, or newlines
survive) so a paused download resumes with the exact same browser session. Header
values are stripped of CR/LF before they reach `libSceHttp`, so the web form can
never inject additional headers.

Each request is traced line by line into `/data/pkg/oribusdm.log`
(`[probe] createTemplate`, `setSslCallback`, `disableStrictTlsFlags`,
`createConnection`, `createRequest`, `sendRequest`, `status`,
`getAllResponseHeaders`, `cleanup delete*`) and the first few sessions are
mirrored into the boot trace. A sample is in
[`docs/probe_trace_example.txt`](docs/probe_trace_example.txt).

### The boot splash

The PS4 compositor keeps `sce_sys/pic1.png` on screen until the title asks it to
go away. v1.0.3 loads the internal SystemService module during initialisation and
calls `sceSystemServiceHideSplashScreen()` **immediately after the first
dashboard frame has been flipped**, so the splash is replaced by the live UI on
the first vsync. The call is also issued from the failure screen, otherwise a
failed boot would leave the splash covering the error report.

The main loop drains the shell event queue (`sceSystemServiceReceiveEvent`) every
250 ms and round-trips `sceSystemServiceParamGetInt()` every 3 s, which keeps the
system service in a normal state and proves the service is still answering. Both
appear in `/data/OribusDM_boot.log`.

### Threads and the C++ runtime on PS4

v1.0.2 removed the last `std::condition_variable` from the program. The engine used
`wait_for()` for its idle loop, and on this libc/libc++ combination the first timed
wait (at ~250 ms, matching the crash trace exactly) ends in `std::terminate` rather
than returning — `std::terminate` fires inside the library and cannot be caught by
the caller. The engine now polls with `sceKernelUsleep()` every 100 ms, which costs
nothing measurable and has no dependency on the console's condvar implementation.

All threads are created through `oribus::Thread` (`include/thread_util.hpp`), which
requests a **1 MiB stack** with `pthread_attr_setstacksize()` (falling back to the
runtime default if the console rejects it) and fences the entry point with a
catch-all, so a worker can never take the whole application down. The same firewall
wraps every dashboard frame: a failing frame is logged and skipped instead of
terminating the process.

---

## Limitations

* Only **ZIP** archives can be extracted on-console. `.rar` and `.7z` are detected
  and refused with a clear message (no open-source RAR decompressor can be
  shipped in a homebrew PKG without licensing concerns).
* TLS certificate verification is intentionally permissive: the PS4 trust store does
  not cover every CDN used for homebrew packages, so the app accepts the chain and
  relies on the user's source. Do not use it for anything security-sensitive.
* Single-file downloads per job; a job queue is supported but only one job downloads
  at a time (sixteen connections already saturate most connections).

---

## License

MIT — see [LICENSE](LICENSE). The vendored `include/miniz.h` is public domain /
MIT-0 (Rich Geldreich, RAD Game Tools, Valve Software) and is generated by
`tools/build_miniz.py`.
