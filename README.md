# OribusDM

**A native, multi-threaded HTTP/HTTPS download manager for the PlayStation 4.**

Built from scratch against the [OpenOrbis](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain)
toolchain — no libcurl, no managed runtime, no external services. OribusDM pairs a
24-stream ranged download engine with a controller-first 1080p dashboard and a
POSIX-socket web UI, all in C++17.

`Title ID: ORBD00001` · `Content ID: IV0000-ORBD00001_00-ORIBUSDM00000000` · `v1.0.33`

![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)
![Platform: PS4 / OpenOrbis](https://img.shields.io/badge/platform-PS4%20%2F%20OpenOrbis-003791)
![Language: C++17](https://img.shields.io/badge/C%2B%2B-17-00599C)
![Host tests: 1406](https://img.shields.io/badge/host%20tests-1419%20passing-brightgreen)
![Version](https://img.shields.io/badge/release-v1.0.33-4C8DFF)

![OribusDM dashboard](docs/dashboard.png)

---

## Overview

OribusDM turns a PlayStation 4 into a self-contained download appliance. Paste one
or more direct links from your PC or phone on the same network, and the console
downloads them in parallel, resumes across reboots, checks free space before it
starts, and drops the finished file straight into `/data/pkg/` — the folder
GoldHEN's package installer already watches.

* **Native FreeBSD/Orbis application** — x86-64, C++17, LLVM + LLD, linked against
  the firmware's own `libSceHttp`/`libSceSsl`/`libSceNet` stacks.
* **24-stream HTTP `Range` engine** with dynamic work stealing, four hedged
  reserve slots and byte-exact resume.
* **Direct PKG installation** — drag a `.pkg` onto the web UI and the console
  installs it from the browser's own bytes, no second copy on disk.
* **Two first-class interfaces** — a DualShock 4 dashboard on the TV and a
  responsive web UI at `http://<PS4-IP>:8080`, including **Pause / Resume /
  Cancel** on every job card.
* **One-click saved-package install** — every `.pkg` in the saved-files list has
  an **Install** button; the console's own BGFT task starts immediately, even
  mid-game through the background plugin.
* **Auto-Install Completed PKGs** — a persisted toggle on `:8080` hands each
  newly finished package straight to the PS4 installer and shows a system toast.
* **On-console PRX diagnostics** — `module_start` writes the detected
  process/title, guard verdict and `:8080` state to
  `/data/pkg/.oribusdm_prx.log`; the TV HUD surfaces it in the
  `Background Plugin:` line.
* **SceShellUI-only background plugin** — `plugins.ini` registers the PRX under
  `[NPXS20001]`, `[SceShellUI]` and `[ShellUI]` only, and **purges** it from
  `[global]`/`[default]`, so GoldHEN can never load it in `ORBD00001` or a retail
  game. That `[global]`/`[default]` injection is exactly what caused
  `CE-34878-0`.
* **Live SceShellUI injection, no reboot** — when `:8080` is not already up, the
  app finds `SceShellUI` with `sysctl`, `PT_ATTACH`es it, maps a tiny RWX stub
  that calls `sceKernelLoadStartModule("/data/GoldHEN/plugins/OribusDM.prx", …)`,
  restores the registers and detaches. The plugin then owns `:8080` on the home
  screen **and** in every game, and closing the app does not stop it.
* **Raw 1-second speed, zero sampling dropouts** — every `sceHttpReadData`
  result bumps a lock-free atomic, and the HUD/web readout is the exact byte
  delta across a fixed **1.0 s** window with **no EMA**. There is no scheduler
  dependency, so rotations and bisections can never show `0 B/s`.
* **Sub-second slow-stream eviction** — eight pre-TLS-handshaked standby sockets
  wait next to the 24 workers. A stream below **45% of the active cohort median**
  over a **750 ms** window is bisected (down to **512 KiB**) and replaced, with at
  most **2 rotations per 250 ms** so a CDN burst limiter is never tripped.
* **Endgame tail racing** — with **≤ 32 MiB** left and nothing left to bisect,
  three workers race the remaining ranges through warm connections; the first
  writer wins and every duplicate is cancelled. No more 0 B/s ↔ 4–5 MB/s
  alternation in the final percent of a large `.pkg`.
* **Fresh-link advisory** — when the signed URL starts degrading (new
  `Range`/standby attempts rejected, streams collapsing, or speed stuck below
  **35% of the session peak for 10 s**), `/api/status`, the web card and the TV
  HUD show **“Fresh link will boost speed”** with a one-click **Refresh Link**
  action, before the transfer hard-stops.
* **OrbisOS-native injection** — `SceShellUI` is found with
  `sceKernelGetProcessName` (resolved through `sceKernelDlsym`) instead of the
  `sysctl(KERN_PROC_PROC)` that returns `ENOSYS` on retail firmware, with a
  `/mnt/proc` → `/proc` status-file fallback.
* **No symbol collisions, no relocation-time syscalls** — `OribusDM.prx` is
  built with `-fvisibility=hidden` plus a version script (only
  `module_start`/`module_stop` are exported), links `-Bsymbolic`, and has **no**
  `__attribute__((constructor))`. The strict host guard is the first statement of
  `module_start`, before `.init_array`, `sceNet`, `sceSsl`, threads or `:8080`.
* **A companion GoldHEN background plugin** — `OribusDM.prx` keeps downloading
  while you play a PS4 game, and the `.pkg` app automatically installs it and
  turns into a live TV client of the running plugin.
* **A single `.pkg`** — the background plugin is bundled inside it at
  `/app0/assets/OribusDM.prx`; no FTP, no separate download step, no telemetry.

### What it does well

| Capability | Detail |
| --- | --- |
| Parallel ranged downloads | **24 primary** `Range:` streams + **4 reserves** + **8 HEAD-warmed standbys** (36 connections peak), re-split on completion |
| Connection reuse | one HTTP/1.1 keep-alive `conn_id` per worker across sequential `Range` requests and work-steal bisections; recreated on network error, early EOF or a URL/host change, plus **8 HEAD-warmed standby** sockets adopted without a TLS handshake |
| Stall failover | libSceHttp receive timeout tightened to **800 ms** while streaming, so a silent CDN packet stall fails over to a warm standby in under a second |
| Receive window | **512 KiB** libSceHttp receive block (`sceHttpSetRecvBlockSize`), plus `SO_RCVBUF`/`TCP_NODELAY` on raw libSceNet sockets |
| Redirects | `301`/`302`/`307`/`308` followed on the probe **and on every `Range` request** (5 hops), so refreshed CDN edge redirects work on all workers |
| Expired links | **3 consecutive** 401/403/410/HTML responses move the job to `Link expired - refresh URL to resume`, keeping the `.part` bitmap; a refresh flushes and re-warms the standby pool for the new URL |
| Saved files | non-log dotfiles (`.oribusdm.lock`, …) and incomplete `.part` temporaries are hidden; **every `*.log`** — including `.oribusdm_prx.log` and `.oribusdm_inject.log` — is listed with a **View** button (`GET /api/log?file=…`) |
| Fresh-link advice | `fresh_link_recommended` + `fresh_link_reason` in `/api/status`; a **“Fresh link will boost speed”** pill with a one-click **Refresh Link** on the active web card, and the same text on the TV HUD status line |
| Inspection | all injection breadcrumbs are mirrored into `oribusdm.log`, and repetitive storage-provider misses are logged once per path/reason instead of on every poll |
| Speed telemetry | lock-free `std::atomic<uint64_t>` byte counter on the receive path; **exactly 1.0 s** raw delta, no EMA, no scheduler dependency |
| Straggler handling | after 2 s warmup, any stream under **45% of the 750 ms active-cohort median** is bisected (down to **512 KiB**) and rotated onto a pre-warmed standby; **max 2 evictions per 250 ms** |
| Endgame | at **≤ 32 MiB** remaining with no slice ≥ 512 KiB to bisect, **3 workers** race the tail through warm sockets; first writer wins, duplicates cancelled |
| Tail end | steals continue down to **512 KiB**; at **32 MiB** remaining and nothing left to bisect, **3 workers** race the tail and only the first delivery commits |
| Disk I/O | **256 KiB** `sceHttpReadData` chunks feeding a **512 KiB** arena; a bounded **128 MiB** offset-sorted async queue and one writer thread `pwrite()` every out-of-order block at its own offset — no contiguous frontier, no head-of-line stall |
| Pre-allocation | `ftruncate()` reserves the extent before the first byte |
| Free-space guard | `fstatfs()`/`getfsstat()` pre-flight with a **64 MiB** safety margin |
| Resume | persistent `.state` sidecar, offset-exact across reboots |
| Expired links | detected (401/403/410, HTML page, size change) and preserved for a refresh |
| Live hot refresh | paste a fresh signed URL into the active job card or TV HUD; the next requests use it while healthy sockets keep draining, no pause/restart |
| Storage | firmware counters (`sceAppInstUtilGetSize` / `sceKernelGetFilesystemFreeSpace`) first, then `fstatfs()`, then `getfsstat()`; clean fallback when the sandbox hides everything |
| Redirects | `301`/`302`/`303`/`307`/`308` followed on probe and every range request (5 hops, cross-host), HTML-for-binary rejected |
| Diagnostics | one-click **View** for `oribusdm.log` (64 KiB tail), live `storage_diag` in `/api/status` |
| Direct install | drag & drop a `.pkg`: BGFT/ShellCore streams it from the browser through a loopback Range relay into `/user/app` |
| Background downloads | optional GoldHEN plugin (`OribusDM.prx`) runs the engine + `:8080` in `SceShellUI`/games; the same **128 MiB** async writer ceiling, allocated on demand |
| Auto-install | the `.pkg` copies its bundled plugin to `/data/GoldHEN/plugins/OribusDM.prx` only when missing/byte-different, then idempotently ensures it is listed once under `[NPXS20001]`, `[SceShellUI]` and `[ShellUI]` and **removes** it from `[global]`/`[default]`, preserving every other line and writing a `.bak` |
| Live injection | `sceKernelGetProcessName` scan (procfs fallback) → `PT_ATTACH` → remote `sceKernelMmap` → `sceKernelLoadStartModule` shellcode → `PT_DETACH`, with a flush-on-write breadcrumb per stage mirrored into `oribusdm.log` |
| TV client mode | if the plugin already serves `127.0.0.1:8080`, the app polls `/api/status` and forwards controls instead of starting a second engine |
| Remote controls | browser **Pause / Resume / Cancel** on every job card via `POST /api/{pause,resume,cancel}` |
| Saved-file install | **Install** on any saved `.pkg` via `POST /api/install`; BGFT's `RegisterTaskByStorageEx` installs the existing file without a second copy |
| Auto-install | persisted **Auto-Install Completed PKGs** toggle (`/data/pkg/.oribusdm.conf`); completed packages are handed to BGFT once and announced with a toast |
| Startup/retry | worker connects staggered by **35 ms** per slot and retries jittered by `(slot * 37) % 150 ms` to avoid `0x804101C9` bursts |
| Session-gated hosts | custom `Referer` / `Cookie` injection on probe and chunks |
| Archives | streaming ZIP extraction on console (zip-slip safe) |
| Home-screen tile | full-bleed, opaque **512×512** square edge-to-edge; the PS4 draws its own mask, so the artwork has no squircle outline, border, padding or transparent corners |

---

## How a download works

```
        ┌─────────┐   HEAD → Range: bytes=0-0 → plain GET
 URL ──▶│  PROBE  │   learns length, range support, filename, status
        └────┬────┘
             │  plan_chunks(total, connections)
             ▼
        ┌─────────┐   24 claims + 4 reserve probes + 8 warm standbys:
        │ ENGINE  │     • a 256 KiB read buffer (heap) per worker
        │ claims  │     • 512 KiB block → bounded async queue → sorted pwrite()
        └────┬────┘     • finished workers bisect the largest claim
             │            (>= 2 MiB); slow spans get a hedged probe
             │  every 2 s: chunk offsets → <file>.state
             ▼
        ┌─────────┐   ftruncate(total) → fsync → optional unzip
        │ FINISH  │
        └─────────┘
```

1. **Probe.** A `HEAD` request reads `Content-Length`, `Accept-Ranges` and
   `Content-Disposition`. Servers that reject `HEAD` (a common CDN behaviour) are
   re-probed with a one-byte ranged `GET`; hosts that reject that too are probed
   with a plain `GET` whose body is never read. Every probe follows up to five
   `301`/`302`/`303`/`307`/`308` redirects (including cross-host ones such as
   GitHub Releases → `objects.githubusercontent.com`) and hands the workers the
   resolved URL and real length. Segmented downloading is only used when the host
   genuinely supports it.
2. **Plan.** `plan_chunks()` divides `[0, total)` into contiguous ranges, folding
   the remainder into the final chunk. Every byte is covered exactly once — a
   property enforced by host tests across awkward sizes.
3. **Stream.** One worker per range opens its own request, streams into a heap
   read buffer, fills a 512 KiB block, and pushes it onto the bounded async
   disk queue. One writer thread sorts/merges the batch and issues forward
   positional writes instead of thousands of interleaved tiny ones.
4. **Persist.** Only disk-confirmed intervals reach the `<file>.state` sidecar;
   it is written every two seconds and on pause/exit, so a crash or power loss
   resumes exactly from the last durable byte.
5. **Finish — or survive.** On success the file is `fsync`ed, resized to its
   exact length, and optionally extracted. On failure the chunk bitmap is
   flushed and the job becomes Paused / Failed / **Link expired** with the
   partial file and its `.state` sidecar untouched.

---

## Engineering highlights

### 24-stream range engine with adaptive back-off

The engine opens 24 primary TLS connections, holds four reserve slots
(`kMaxWorkers = 28`) and parks eight more pre-handshaked **standby** sockets, so
the peak is 36 libSceHttp connections. The pool budget is a compile-time
invariant rather than a comment:

```cpp
constexpr size_t kPeakHttpConnections = kMaxWorkers + kStandbySocketCount; // 36
static_assert(kReceiveWindowBytes * kPeakHttpConnections <= kHttpPoolSize / 2,
              "receive blocks would starve the libSceHttp pool");
// 512 KiB * 36 = 18 MiB  <=  64 MiB / 2 = 32 MiB
```

When a host answers a ranged request with **HTTP 429 or 503**, that is treated as
*"too many streams"*, not a dead link: the job is re-planned at half the
concurrency and retried — **16 → 8 → 4 → 1**. Because chunk boundaries depend on
the stream count, the partial file is truncated and re-planned rather than
mis-resumed; once a single stream is reached the ladder cannot demote further, so
it always terminates. A 429 on a single stream is a real rate limit and fails
normally. The equivalent `8 → 4 → 1` and `12 → 6 → 3 → 1` ladders still apply to a
job restored from an older sidecar.

### Work stealing, hedged reserves and tail duplication

A fixed 24-way split is only optimal while every stream runs at the same speed.
Two mechanisms adapt to stragglers without ever risking a live socket:

* **Work stealing.** When a worker finishes its range it finds the active claim
  with the largest unread span. If at least **512 KiB** remain (one full write
  coalescer flush), it bisects that span at the midpoint, clamps the victim's
  `end` (the victim's socket stays open and simply stops at the new boundary) and
  takes the upper half. The 512 KiB floor keeps all 24 streams working almost to
  the last byte instead of parking workers next to a 2 MiB tail.
* **Warm standby rotation (24 + 8).** Eight standby TLS connections are
  handshaked in the background with a **HEAD** request (never a
  `Range: bytes=0-0` GET, so a CDN's per-range limiter is not tripped early),
  spaced 120 ms apart, and parked in a process-wide pool keyed by URL. After a
  **2 s** warmup, the monitor compares each live worker's rolling **750 ms** rate
  against the **median** of the active cohort — not the average, which throttled
  flows drag down with them. A stream below **45% of that median** with at least
  **512 KiB** left is rotated immediately: its stalled chunk is bisected at the
  midpoint, the slow socket keeps the lower half, and the reserve streams the
  upper half through the already-handshaked standby connection. Both transfer
  slots stay busy, no byte is duplicated, and the 150-400 ms TLS handshake never
  enters the critical path. At most **two evictions per 250 ms** tick are
  dispatched, so the CDN's burst limiter never sees four swaps at once; the
  warm-up thread tops the pool back to eight after every rotation, and the
  rotated-out worker drops its own degraded keep-alive between requests (never
  from another thread) so its next `Range` request starts on a healthy flow.
* **Hedged probe fallback (below 512 KiB).** A chunk too small to bisect is raced
  by the same reserve with the original hand-over probe: a fresh request at the
  victim's current offset while the slow socket keeps running. Only when the probe
  returns `206` **and** delivers its first clean chunk does OribusDM clamp the
  victim and hand the remainder to the reserve. A probe that fails (timeout,
  `5xx`, or a `200` mismatch) is abandoned with a **2 s** cooldown and the live
  socket is left untouched. The commit verifies the victim still owns the same
  claim, so a worker that finished and moved on during the probe can never be
  clamped by mistake.
* **Endgame tail racing (≤ 32 MiB).** When no idle worker can acquire or bisect
  anything (everything left is below 512 KiB) and the whole job has **32 MiB or
  less** left, up to **three workers** may race the remaining uncompleted ranges
  through warm standby sockets. The first one to deliver a clean chunk wins
  `commit_hedge()`, clamps the owner and takes the remainder. Every duplicate
  observes the moved boundary and aborts without writing or counting its bytes
  twice, which removes the 0 B/s ↔ 4-5 MB/s alternation in the final percent of a
  large `.pkg`. A latched/expired link disables the whole mechanism.
* **Three-strike expiry latch.** Three consecutive `401`/`403`/`410` (or an HTML
  error page served where the binary should be) across fresh Range requests and
  standby probes flip a job-wide `link_expired` latch. One or two strikes only
  retry on a fresh connection, so a single bad CDN edge cannot abort a 40 GB
  download. A
  stolen span is handed back to the victim by extending its end when it is still
  connected; otherwise the span stays unowned in `.state`. The thief or reserve
  retires without a retry, and no further steal or hedge request is issued — the
  remaining authenticated sockets drain to completion before the job settles
  into **Link expired**.

Progress is persisted as merged completed byte intervals, so any number of
splits and hedges survives pause, resume and `Link expired` exactly.

### Bounded async offset-sorted disk writer

A socket read rarely returns exactly one buffer's worth of data. Writing every
fragment straight through turns 24 streams into a storm of small, interleaved HDD
writes; on a 5400 rpm PS4 drive each seek costs milliseconds, which is exactly
the occasional 6 MB/s dip in the sustained floor. v1.0.24 separates the two
speeds completely:

* each network worker owns a private **512 KiB** heap arena and `memcpy`s
  `sceHttpReadData` fragments into it without taking the range mutex;
* a full (or claim-boundary) arena is pushed as `{offset, length, block}` onto a
  thread-safe **`AsyncDiskWriter`** queue and the worker immediately returns to
  `sceHttpReadData()` — no `pwrite()` and no HDD seek on the network path;
* the queue is bounded at **256 × 512 KiB = 128 MiB**, allocated lazily and
  recycled through a free list. A producer waits only when every buffer is in
  flight (clean TCP backpressure), never on disk I/O itself;
* there is **no contiguous-frontier barrier**. Each queued block is `pwrite()`d to
  its own file offset as the ascending batch reaches it, even when every earlier
  offset is still missing. A single stalled connection therefore cannot pin the
  other 23 workers behind it — with the old frontier rule one slow flow could
  freeze the whole queue mid-download and at the tail;
* one **dedicated writer thread per job** drains each wake-up batch, sorts it by
  ascending file offset, merges adjacent contiguous blocks into a reusable
  scratch buffer, and writes forward across the file. That turns 24-way random
  head thrashing into a forward sequential sweep on `/data/pkg` and
  `/mnt/usb0`;
* the range scheduler's live `done` advances at **enqueue** time, so the UI
  speed, work stealing and hedges still see real-time network bytes;
* a separate **`DurableProgress`** watermark advances only after `pwrite()`
  returns. `save_job_state()` serialises only that watermark, so a power loss
  can never record an unflushed RAM block as downloaded. The `.state` sidecar
  may therefore lag the UI by one batch; the next resume simply re-fetches those
  bytes;
* `flush_and_stop()` is called on pause, cancel, link expiry, disk error and
  completion. Every queued block is written and the writer thread is joined
  **before** `close(fd)`; only then does the background durability thread run
  the final `fsync()`;
* an `ENOSPC`/`EIO`/short `pwrite()` latches the writer's error, wakes blocked
  producers, and propagates back through `AsyncChunkWriter` so the job enters
  `Paused` with the exact storage error (for example
  `disk write failed at offset …: No space left on device (errno 28)`) instead
  of silently dropping bytes.

The existing `ChunkWriter` remains as the synchronous reference implementation
exercised by the host tests; the live engine uses `AsyncChunkWriter` from
`include/async_disk_writer.hpp`.

The final durability step is also off the network path: once every worker has
stopped and the async queue is flushed, the job publishes its completion metrics
and `Completed` state immediately, then a small background thread does the
`fsync()`/`close()` (and removes the `.state` sidecar on success). A 36 GB
`fsync()` can take seconds, and doing it before the metrics used to make the
speed readout collapse right at 100%. A sidecar left behind by a crash before
that sync is detected on the next boot and discarded, because it already covers
every byte.

### Extent pre-allocation

A brand-new output file is `ftruncate()`d to its final length immediately after
it is opened, so PFS/exFAT reserve the extent up front instead of extending the
inode (and zeroing sparse gaps) while 16 writers race across it. The policy is
deliberately conservative:

* **fresh files only** — a resumed file already spans its final size and may hold
  completed chunks past the first missing byte, so it is never truncated;
* pre-allocation is a **performance hint**: a filesystem that refuses it is logged
  and the download keeps growing on demand.

### Free-space pre-flight with `statfs()`

On the console, `statvfs()` is a libc stub that returns success with all counters
zero, which made every free-space readout say `0 B free`. OribusDM calls
`fstatfs()` on an opened descriptor instead (`f_bavail * f_bsize`) and keeps
`statvfs()` for macOS/Linux host builds. The engine can then refuse an impossible
download before it starts:

```
Not enough free space (need 45.2 GB, only 12.1 GB free)
```

The check runs only when `Content-Length` is known and no `.state` sidecar is
resuming an already-allocated file, and keeps a 64 MiB margin for the sidecar and
any later extraction. An unknown size or an unreadable free count never blocks —
a false rejection is worse than a late `ENOSPC`.

### Direct PKG installation — drag, drop, install

The web UI's **Direct Install PKG** dropzone never uploads the file: the browser
keeps the `File` and the console pulls only the ranges it needs.

1. JavaScript reads the first 4 KiB locally, base64-encodes it, and posts
   `{filename, size, header_b64}` to `POST /api/stream-session`.
2. The server parses the PS4 PKG header (magic `0x7F434E54`, content id at
   `0x48`, body offsets, version date) plus an embedded `param.sfo` when the
   window contains one, then resolves `libSceBgft.sprx` / `libSceAppInstUtil.sprx`
   with `sceKernelLoadStartModule` + `sceKernelDlsym` (nothing is hard-linked, so
   firmware without BGFT still boots).
3. BGFT is registered with the exact content id, title and package size, pointed
   at `http://127.0.0.1:8080/stream/<id>/<file>.pkg`, and started.
4. ShellCore opens `GET /stream/...` (with `Range`). The server hands the requested
   window back to the browser through `GET /api/stream-pull/<id>` →
   `file.slice(start, end + 1)` → `POST /api/stream-push/<id>` and writes those
   bytes straight into the BGFT socket. No package is ever written to `/data/pkg`.
5. `/api/status` reports `transferring` → `promoting` → `installed` with bytes and
   percentage; the page shows throughput and asks the user to keep the tab open.

If BGFT cannot be loaded or refuses the registration, the same relay falls back to
writing `/data/pkg/<file>.pkg` through a positional writer and says so in the UI.
A HEAD to the stream URL answers `200 OK` with `Accept-Ranges: bytes`,
`Content-Type: application/octet-stream` and the true `Content-Length`.

### Staggered worker connects — no more `0x804101C9`

Twenty-four TLS handshakes in the same millisecond are what triggered
`0x804101C9` (`SCE_HTTP_ERROR_BUSY` / CDN handshake rate limits) and made the
first second of a download unreliable. Primary slot *n* now waits *n* × **35 ms**
(0–805 ms across slots 0–23) before its first `Range` request; the four reserve
hedge slots stay demand-driven and unstaggered.

The same collision returns mid-transfer when several slots retry after a transient
error: identical backoffs expire on the same millisecond and burst the HTTP stack
again. Every retry now adds a deterministic per-slot offset
**`(slot * 37) % 150 ms`** — 24 distinct offsets across slots 0–23 — so a retry storm is spread over 150 ms. Both schedules are compiled and
host-tested, so the spacing cannot drift.

### Keep-alive across work steals, 512 KiB window, 24 streams

A work steal bisects a claim, but it does not change the file's host. v1.0.23
keeps the worker's `sceHttpCreateConnectionWithURL` handle (`conn_id`) alive
across sequential `Range` requests instead of deleting the connection and
re-handshaking TLS for every bisection:

* on the next request the worker deletes only the old `sceHttpCreateRequestWithURL`
  handle and reuses `conn_id` when the scheme/host/port match;
* the reuse tracker is per worker thread, so 24 primaries and four reserves each
  keep exactly one connection and release it through
  `HttpClient::release_thread_connection()` before the thread exits;
* eight additional HEAD-warmed connections sit in the standby pool, so a
  rotation adopts an already-handshaked TLS session instead of opening one;
* a redirect or `POST /api/hot-refresh` that changes the origin drops the old
  `conn_id` and creates a new one; a token-only refresh on the same host keeps
  the TLS session;
* `SCE_HTTP_ERROR_NETWORK` (`0x80431063`), `SCE_HTTP_ERROR_TIMEOUT`, `EPIPE`,
  `ECONNRESET`, `ENOTCONN` and an early EOF on a known `Range` length invalidate
  the cached handle; a send failure retries once immediately on a fresh
  connection, while a read failure leaves the next retry to re-handshake cleanly;
* a response with `Connection: close` drops the handle before it can poison the
  next request.

The libSceHttp pool is sized for the larger pool and the wider window:
`64 MiB` HTTP, `8 MiB` SSL and `64 KiB` net. `sceHttpSetRecvBlockSize()` is the
libSceHttp-exposed equivalent of `SO_RCVBUF`, set to **512 KiB**
(`kReceiveWindowBytes`) so the 36-connection peak stays well inside the pool
budget. For descriptors OribusDM owns, the `:8080` server calls
`sceNetSetsockopt()` for both `SO_RCVBUF` and `TCP_NODELAY` through
`tune_tcp_socket()` in `ps4_modules.cpp`; libSceHttp owns the download socket
itself, so its receive block is the supported knob there and the template's
receive timeout is tightened to **800 ms** while a transfer streams.

The primary pool scales from 16 to **24** staggered streams (plus the same four
reserve slots, 28 worker connections). The startup window becomes
`0..805 ms` and the retry jitter remains `(slot * 37) % 150 ms`; both schedules
are host-tested for all 24 slots. **The live speed calculation is untouched**:
the monitor still samples `ranges.total_done()` and applies the same `0.55/0.45`
exponential smoothing, so the speed readout remains an honest measured value
rather than a connection-count estimate.

### Quiet probe logs and live `storage_diag`

A large download opens thousands of requests; logging every header add or
connection delete filled `oribusdm.log` within minutes and pushed the boot trace
out of the 64 KiB `/api/log` tail. Per-header (`addAcceptHeader`,
`addAcceptEncodingHeader`, `addUserAgentHeader`, `addRangeHeader`) and teardown
(`deleteRequest`, `deleteConnection`) calls are now silent on success; failures,
redirects, non-2xx statuses and the first few probe sessions are still logged.
`/api/status` carries a one-line `storage_diag` such as
`/data/pkg: fstatfs failed errno=13; getfsstat matched -> mount=/data total=… free=…`,
so a refused mount is visible without opening the log at all.

### Browser-session header injection

Many file CDNs reject unknown clients with `401`/`403` while serving the same URL
to a browser-shaped request. The web UI's *Add browser headers* panel accepts a
`Referer` and a raw `Cookie`; both are sanitised (control bytes and CR/LF
stripped), sent on the probe and on every chunk request, and persisted in the
`.state` sidecar so a resume keeps working. The user agent is derived from
`kAppVersion` so it can never drift from the release.

URLs are also normalised before they reach `libSceHttp`: raw brackets, braces,
pipes, carets and spaces in the path are percent-encoded (a raw `[` in the path
crashes the firmware's IPv6-aware parser), while IPv6 literals in the authority
and existing `%XX` escapes are preserved.

### Redirects, and refusing an HTML page for a binary

File hosts rarely serve the link you paste. GitHub Releases answers `302` to a
signed `objects.githubusercontent.com` URL; mirrors answer `301`/`307`/`308`;
some answer `303`. OribusDM follows up to **five** hops, reusing `conn_id` for a
same-origin hop and opening a fresh connection only when the host changes;
absolute, protocol-relative and relative `Location` values are resolved, and a
chain that does not terminate is rejected. The initial `HEAD`/ranged `GET`
probe walks the chain first and records the final URL, so the 24 workers connect
straight to the CDN instead of re-walking the redirect five times each.

A redirect that lands on a login page is the classic silent failure: a 200 OK
with `text/html` and a 12 KB body gets saved as `Game.pkg`. When the final
content type is HTML/XHTML and the target name ends in `.pkg`, `.zip`, `.bin`,
`.iso`, `.rar` or `.7z`, the probe (and every worker response) fails with:

```
Received HTML page instead of file (check URL or private repo auth)
```

The partial file and its `.state` are left untouched, so a fresh authenticated
link resumes from the bytes already on disk.

### Crash-safe `.state` sidecars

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

The sidecar is written every two seconds and on pause/exit, and restored at
startup as a paused job. On resume the saved stream count is adopted **before**
planning, so a download paused under an older build keeps its original boundaries
instead of being re-mapped onto 16 chunks. A corrupt or mismatched sidecar is
discarded and the file restarts from zero — it can never produce a corrupt
download.

### Fail and survive: an expired link never costs you the download

Session links expire, and when they do the host may answer `401`/`403`/`410`,
redirect to an HTML login page, or start serving a different payload. Each of
those used to be a chance to lose a multi-gigabyte partial file. They are now
treated as resumable conditions:

* the chunk bitmap is flushed to disk and the job becomes **Link expired**;
* a failure never truncates or unlinks the partial file or its `.state` sidecar;
* a `200 OK` carrying `text/html`, or a `Content-Length` that disagrees with the
  saved size, is rejected before a byte is written;
* the console shows *"Link expired (progress saved) - paste a new link in
  Refresh Link on your PC or phone"*, and the web UI shows the same message with
  the **Refresh link** field focused automatically;
* only an explicit **Cancel** — or **Cancel & delete** in the web file browser —
  removes the partial file and its sidecar.

### Live hot refresh — a new token without stopping the download

An expired signed URL used to be a settle-then-resume event: healthy sockets
drained, the job became **Link expired**, and the user pasted a replacement in
the Refresh Link form. v1.0.22 removes the stop entirely.

* **Atomic target snapshot.** The URL, resolved redirect target, Referer and
  Cookie live behind one mutex. Every worker copies that snapshot immediately
  before `HttpClient::fetch()`; a swap therefore changes the *next* request and
  never mutates a URL libSceHttp is currently parsing. Sockets already inside a
  read keep their old authenticated request and finish their bytes.
* **Single-strike grace window.** When `link_expired` trips, workers that finish
  their current range park for up to **20 s** instead of tearing the job down.
  The job stays `Downloading` with `link_expired: true`, so both UIs can show the
  live banner and the real `active_streams` count while healthy sockets drain.
* **`POST /api/hot-refresh`.** Accepts `{job_id, url, headers?}` (flat
  `referer`/`cookie` fields also work). The new link is probed with the same
  HEAD → ranged GET → plain GET ladder as startup, including redirect
  resolution, the HTML-for-binary guard and a same-size check against the bytes
  already on disk. A rejected link leaves the live target, latch and progress
  exactly as they were.
* **Atomic swap.** On success the target fields are replaced under the target
  mutex, `link_expired`/`range_expired`/hedge cooldown are cleared, the request
  epoch is bumped and parked workers plus the four reserve slots wake within
  100 ms. Stealing, hedges and tail racers resume at full 24-stream speed with
  every completed range and byte count preserved. A `LinkExpired` job is
  re-queued instead, loading the rewritten sidecar against the new URL.
* **Both UIs.** `/api/status` now carries `link_expired` and `active_streams` on
  every job. The web card shows an amber **Hot-Refresh Link** field and
  **Apply** button; the console HUD shows
  `Token expired (N streams active) - paste fresh link on :8080 to keep full speed`.

### Storage that tells the truth

On retail hardware the OpenOrbis libc's `statvfs()`/`statfs()` do not surface
the kernel counters, and its `syscall()` is a stub that returns `-1`/`ENOSYS`
without entering the kernel. v1.0.22 adds the firmware's own counters as the
**primary** internal provider: `sceAppInstUtilGetSize` is resolved from
`libSceAppInstUtil.sprx` (loaded on demand through `sceSysmoduleLoadModuleInternal`
and `dlsym`, never a hard import) and `sceKernelGetFilesystemFreeSpace` is
scanned for across every resident module. Either export may be missing; a miss
is logged and falls through to the fstatfs path below. The result is cached for
2 s on success and 5 s on failure, so the per-frame HUD does not call into the
firmware on every frame.

OribusDM then opens the mount and calls
`fstatfs()` on the descriptor — libc forwards it to libkernel's real `_fstatfs`
— reading the reply through the FreeBSD 9 layout with compile-time asserted
field offsets. If the sandbox refuses a directory descriptor (`EISDIR`/`EACCES`),
the probe retries on a regular file inside the mount (`oribusdm.log`, or a
temporary `.oribusdm_probe`) so the counters still resolve. A missing leaf walks up `/data/pkg → /data → /user → /`; USB
sticks are tried at `/mnt/usb0` then `/mnt/usb1` and never fall back to internal
space. The first probes log their exact `open`/`fstatfs` return codes and
`errno` to `/data/pkg/oribusdm.log`, so a refused mount is immediately
diagnosable. The console shows **free of total** for both destinations, and the
web UI adds a storage strip plus a save-destination switch, so the same numbers
and controls are available from a browser.

If `open()` and both `fstatfs()` attempts fail, the last resort is the kernel
mount table: `getfsstat(MNT_NOWAIT)` fills an array of 472-byte FreeBSD 9
`statfs` records, and the longest `f_mntonname` prefix covering the requested
path (`/data/pkg`, `/data`, `/user`, `/`, `/mnt/usb0`, `/mnt/usb1`) supplies the
counters. `getfsstat` is resolved through the loaded-module table rather than
linked as a hard eboot import, so firmware that does not expose it still boots;
either way the outcome — module scan, mount list, matched mount — is written to
`oribusdm.log`.

When every provider still returns nothing (`!storage.internal.ok` or a zero
`total`), the readout deliberately omits `unavailable` and `0 B free`. The web
storage strip and console HUD show the destination itself instead —
`Internal (/data/pkg) - USB not connected`, or
`Internal (/data/pkg) - USB 12.2 GB free` when `/mnt/usb0` is mounted. A mounted
stick whose counters are hidden is named by its mount point, never given a
fabricated number. The saved-files header follows the same rule and drops its
`· 0 B free` suffix.

---

## Interfaces

### Web UI — `http://<PS4-IP>:8080`

A dependency-free POSIX-socket HTTP/1.1 server. Open it on any PC or phone on the
same network, paste direct links, and tap **Download on PS4**.

| Route | Purpose |
| --- | --- |
| `GET /` | responsive dashboard |
| `GET /api/status` | queue, progress, speed, ETA, `link_expired`, `active_streams` as JSON |
| `GET /api/health` | liveness probe |
| `POST /api/add` | queue URLs (JSON, form, or raw paste) |
| `POST /api/pause` | pause a job (`{"job_id":7}`); returns the updated job status JSON |
| `POST /api/resume` | resume a paused / link-expired / failed job, preserving its offsets |
| `POST /api/cancel` | cancel a job and remove its partial file + `.state` sidecar |
| `POST /api/install` | install an existing `.pkg` from `/data/pkg/` or a USB save root (`{"path":...}` / `{"filename":...}`); rejects traversal/outside roots with 400 and missing files with 404 |
| `POST /api/settings` | persist `{"auto_install_pkgs":true}`; `/api/auto-install` is an alias and `{"enabled":...}` is accepted |
| `POST /api/refresh` | replace an expired URL on a settled job, preserving offsets |
| `POST /api/hot-refresh` | rotate the URL/headers of an actively Downloading job in place; drains healthy sockets, wakes parked workers, clears `link_expired` |
| `GET /api/files` | saved files + real free space + downloaded bytes for active jobs |
| `POST /api/files/delete` | delete a file, or cancel & delete a live job |
| `GET /api/log` | last 64 KiB of `oribusdm.log` (`text/plain; charset=utf-8`) |
| `POST /api/stream-session` | register a dropped `.pkg` and trigger direct installation |
| `GET /api/stream-pull/<id>` | hand the browser the next 1 MiB range to slice |
| `POST /api/stream-push/<id>` | accept the browser's bytes for a pulled range |
| `GET /stream/<id>/<file>.pkg` | Range relay consumed by BGFT/ShellCore |
| `HEAD /stream/<id>/<file>.pkg` | advertises `Accept-Ranges`, type and length |
| `POST /api/target` | switch the save destination (`/data/pkg` ↔ `/mnt/usb0`) |

A **Storage** strip reports real free/total space for internal and USB storage
and switches the save destination from the browser. Every job card carries
**Pause** (while `Downloading`/`Queued`/`Probing`), **Resume** (when `Paused`,
`Link expired`, `Failed` or `Cancelled`) and **Cancel** buttons, so a download can
be driven entirely from a phone or PC without touching the TV HUD. The control
endpoints validate the request: a missing/invalid `job_id` is **HTTP 400**, an
unknown job is **HTTP 404**, and a successful call returns
`{"ok":true,"action":"pause","job":{…}}` with the latest job snapshot.
Because a downloading job settles only after its workers drain, the snapshot
carries `pause_requested:true` and the card shows **Pausing…** until the state
flips to `Paused`. Top-level cards and the
storage bar share a consistent **16 px** vertical gap, so their borders never
touch. An active job whose token expires grows an inline amber
**Hot-Refresh Link** field and **Apply** button; submitting it calls
`POST /api/hot-refresh` and clears the banner without pausing the transfer. The **Direct Install PKG**
card accepts a drag-and-drop (or file picker) package: it shows throughput,
percentage and the console installation state, and warns that the tab must stay
open until the install completes. The saved-files card lists
every regular file in the folder, surfaces orphaned `.state` sidecars, and shows
**Cancel & delete** for live jobs, **Install** for every finished `.pkg`, and
**Delete** for everything else. The **Install** button shows `Queuing…` while the
request is in flight and `Queued` once BGFT accepted the task. The storage strip
also carries the **Auto-install PKGs: ON/OFF** toggle; its state comes from
`/api/status` and survives restarts via `/data/pkg/.oribusdm.conf`. Completed
files report their true `st_size`; an active download — whose destination is
sparse-preallocated to its final length — reports the bytes actually downloaded
("12.4 MB of 1.8 GB"). A **View** button next to `oribusdm.log` opens the log
tail in a new tab.

Requests are framed with an explicit state machine (`RequestFramer`) because
Chrome/Safari routinely split the request line, headers and body across TCP
segments; an 8 s deadline (30 s for a 1 MiB stream push) keeps a stalled client
from pinning the accept loop. BGFT's long-lived `GET /stream` runs on its own
worker so the accept loop can keep serving the browser's pulls and pushes.

### Console UI — DualShock 4

| Input | Action |
| --- | --- |
| D-Pad ↑ / ↓ | select a download |
| **CROSS** | pause / resume the selected download |
| **SQUARE** | cancel the selected download |
| **TRIANGLE** | a paused / failed / link-expired job asks for a fresh signed link (hot refresh); otherwise extract the selected completed ZIP |
| **CIRCLE** | cancel an active job; press twice on a finished job to delete it from disk (with its `.state`); with no job selected, switch save location between `/data/pkg` and `/mnt/usb0` |
| **L1** | pause all |
| **R1** | resume all |
| **R2** | clear completed/failed entries — asks **[Clear] / [Back]** first |
| **L2** | toggle the saved-files view |
| **L3** | toggle auto-extract |
| **R3** | **Install / Update Background Plugin** (copy `OribusDM.prx`, repair `plugins.ini`, show the status line) |
| **OPTIONS** | type a URL with the system keyboard |
| **TOUCHPAD** | built-in on-screen keyboard |

In the saved-files view: D-Pad selects, `CIRCLE` deletes (press twice), `TRIANGLE`
rescans the folder, and `L2` returns to the queue. Files belonging to an active
download cannot be deleted.

If an active download's token expires while sockets are still draining, the row
turns amber and shows
`Token expired (N streams active) - paste fresh link on :8080 to keep full speed`,
so the fix is visible on the TV before the transfer stalls.

---

## Background plugin — downloads while a game runs

The standalone app is still the primary interface, but v1.0.25 introduced a
companion GoldHEN plugin: **`releases/OribusDM.prx`**. v1.0.26 added
saved-package installs and Auto-Install; v1.0.27/v1.0.28 hardened startup and
added on-console diagnostics; v1.0.29 registered every GoldHEN section scheme;
v1.0.30 gave it the warm standby rotation and the 128 MiB async writer. v1.0.31
stops GoldHEN from injecting it into games and the OribusDM app (the
`CE-34878-0` crash), removes the `.init_array` constructor entirely, and starts
the plugin **inside the running `SceShellUI`** instead - so `:8080` is live on the
home screen and while a game runs, with no reboot. It runs the same `IdmEngine`
and `WebPasteServer` (`:8080`) on a background pthread, so a multi-gigabyte
download continues while a PS4 game owns the foreground.

### Zero-FTP installation

`OribusDM.prx` is bundled inside the `.pkg` at `/app0/assets/OribusDM.prx`. On
every launch the app:

1. Compares the bundled PRX with `/data/GoldHEN/plugins/OribusDM.prx`.
2. Copies it over only when the destination is missing or **byte-different**
   (write to `.tmp`, then atomic rename).
3. Reads `/data/GoldHEN/plugins.ini`, ensures the plugin path appears **exactly
   once under `[NPXS20001]`, `[SceShellUI]` and `[ShellUI]`**, **removes** it from
   `[global]` and `[default]` (a v1.0.30 file is migrated automatically),
   preserves every other section/comment, writes a `.bak` of the previous file
   and atomically replaces it. Running the repair twice produces a
   byte-identical file.

`[NPXS20001]` is the PS4 home screen (`SceShellUI`) matched by **Title ID**, and
`[SceShellUI]`/`[ShellUI]` are the ShellUI **keywords** used by current and legacy
GoldHEN builds. `[global]` and `[default]` are deliberately unused: they load the
PRX into `ORBD00001` and every retail game (`CUSA`/`PPSA`), and a plugin load
inside those processes is what raised `CE-34878-0`.

The PRX itself is hardened. It is built with `-fvisibility=hidden` **and** a
version script (`tools/prx_exports.map`) that localises everything except
`module_start`/`module_stop`, including the statically linked libc++/miniz
archives, and links with `-Bsymbolic`; its C++/engine globals can never interpose
on `eboot.bin` or another host binary. There is **no**
`__attribute__((constructor))`: calling libkernel or the filesystem from
`.init_array` during dynamic-linker relocation is what crashed OrbisOS. The
strict host guard is instead the **first statement of `module_start`**, before
`.init_array`, `sceNet`, `sceSsl`, threads or any `/data/pkg` access. It allows
**only** `SceShellUI`/`ShellUI`/`NPXS20001`; `ORBD00001`, any `CUSA`/`PPSA` game
and every unknown process return `0` immediately, before the engine runtime is
heap-allocated or the instance lock is touched.

### Live SceShellUI injection (no reboot)

When the app starts and `:8080` is not already answering, it loads the plugin into
the running `SceShellUI` itself (`include/shellui_injector.hpp`):

1. Locate `SceShellUI` with **`sceKernelGetProcessName`**, resolved from the
   resident `libkernel`/`libkernel_sys` through `sceKernelDlsym`, scanning PIDs
   `1..4096` for `SceShellUI`, `ShellUI` or `NPXS20001`. `sysctl(KERN_PROC_PROC)`
   returns `errno 78` (`ENOSYS`) on retail OrbisOS, so it is no longer used. If
   the export is unavailable, `/mnt/proc/<pid>/status` and `/proc/<pid>/status`
   are scanned for a `Name:`/`comm:` field instead.
2. `PT_ATTACH` the process and wait for the stop.
3. Resolve `sceKernelLoadStartModule` / `sceKernelMmap` and verify the bytes at
   that address inside the target (re-deriving from the target's libkernel
   mapping if the addresses differ).
4. Call `sceKernelMmap(…, PROT_READ|WRITE|EXEC)` inside the target through a
   breakpoint-guarded register frame, then write the 35-byte shellcode stub into
   the new page.
5. Run the stub: `sceKernelLoadStartModule("/data/GoldHEN/plugins/OribusDM.prx",
   0, nullptr, 0, nullptr, nullptr)`, trap on its `int3`, restore every saved
   register and `PT_DETACH`.
6. Verify the result with a loopback `GET /api/status` on `127.0.0.1:8080`.

Each stage writes one **flush-on-write** breadcrumb (`open` + `write` + `fsync` +
`close`) to `/data/pkg/.oribusdm_inject.log`, and `module_start` adds its own
entry/init/runtime checkpoints. If the injection fails, the last breadcrumb is
shown on the TV HUD, so the failing stage is visible without FTP. The app and the
plugin still arbitrate through `/data/pkg/.oribusdm.lock`, and an atomic `started`
gate makes double `module_start`/`_init` calls a no-op.

The guard result is written as one line to `/data/pkg/.oribusdm_prx.log`
(process, title, verdict, pid, `server=running|not-started`). The `.pkg` app
reads that file and shows it in the HUD.

The TV HUD reports the result in the **BACKGROUND PLUGIN** line:

* `Active - SceShellUI (PID 4242), :8080` — the plugin is serving `:8080` right
  now, injected into (or loaded by) that `SceShellUI` process.
* `Injection failed - run_stub (errno 5): trap failed` — the last
  flush-on-write breadcrumb from the injector, with the exact stage.
* `Installed (reboot once to enable)` — copied/updated and neither the injection
  nor `:8080` succeeded; GoldHEN will load it from `[NPXS20001]` on the next boot.
* `Background Plugin: Not installed` — no bundled asset or the copy failed.

Press **R3** in the TV UI to run the same install/update repair manually at any
time. If the app copied a newer PRX and `:8080` is not currently served, R3
immediately re-runs the live injection, so a first install never requires a
reboot. When an older plugin is still live, the new file simply takes over the
next time `SceShellUI` (or the console) restarts — the running module is never
unloaded underneath its own download.

### Live TV client mode

When the app opens and `/api/health` identifies the plugin on
`127.0.0.1:8080`, it does **not** start its own engine or listener. The TV HUD
becomes a thin client: it polls `/api/status` (jobs, speeds, ETA,
`link_expired`, `active_streams`, target folder) and forwards controller actions
— pause, resume, cancel, add URL, hot-refresh, switch drive, delete file — to the
running plugin. Opening the app therefore never interrupts an active background
download. If the plugin stops answering (six consecutive poll failures), the app
acquires the lock and falls back to its own engine automatically.

### Locking, memory and notifications

* **Single instance.** `/data/pkg/.oribusdm.lock` is an `O_EXCL` PID file with
  stale-owner reclamation. The plugin and the app can never both write `.state`
  sidecars or bind `:8080`.
* **Memory.** The async writer's high-water mark is **256 × 512 KiB = 128 MiB**
  for the app and the plugin alike, but blocks are allocated lazily and recycled:
  a healthy HDD never approaches it, and only a disk that has actually fallen
  behind a 24-stream download holds the full budget — exactly when throttling the
  transfer would be worse. The HTTP pool stays at 64 MiB with 32 MiB of headroom
  even if the firmware charges a 512 KiB receive block to all 36 peak
  connections.
* **Notifications.** The plugin resolves
  `sceSysUtilSendSystemNotificationWithText` at runtime from
  `libSceSysUtil.sprx` and sends a PS4 system toast when a download starts, when
  a link trips `link_expired`, when a job finishes, and when a browser drop
  triggers a Direct PKG Install. If the module is unavailable, notifications
  fall back to the libkernel request used by the app.
* **No UI dependencies.** The PRX deliberately excludes `src/main.cpp`,
  `src/ui.cpp`, `src/system_events.cpp` and `src/system_service.cpp`; it links no
  SDL2, VideoOut or Pad code.

### Saved-package installs and Auto-Install in the plugin

The plugin hosts the same installer path as the app. `POST /api/install` parses
the saved package header, resolves it strictly against the console save roots,
and calls BGFT's `sceBgftServiceIntDownloadRegisterTaskByStorageEx` (resolved
dynamically from `libSceBgft.sprx`) so the existing file is installed in place —
no loopback relay and no second copy. If the StorageEx registrar is unavailable,
the debug registrar is tried. The Auto-Install toggle is persisted in
`/data/pkg/.oribusdm.conf`, restored by `IdmEngine::start()`, and exposed in
`/api/status`; a completed `.pkg` triggers the hook exactly once, then a PS4
toast announces `Installing <filename>...`. Both paths run while a game is in
the foreground because the PRX owns the BGFT handles inside SceShellUI.

Build it with `make plugin` (outputs `releases/OribusDM.prx`). Enable plugin
loading in GoldHEN's Plugins menu; the auto-installed `plugins.ini` entry is
enough.

---

## Installing on a PS4

1. Copy `releases/OribusDM-v1.0.33.pkg` (or your own build) to a USB drive or to
   `/data/pkg/` over FTP.
2. On the console, open **GoldHEN → Package Installer** (or *Settings → Debug
   Settings → Game → Install Package*) and select the package.
3. Launch **OribusDM** from the home screen. The dashboard header shows
   `http://<PS4-IP>:8080`.
4. On a PC or phone on the same network, open that address, paste direct links and
   tap **Download on PS4** — or press `OPTIONS` on the controller and type a URL.

OribusDM is a homebrew package (`APP_TYPE` 1, category `gd`), so it installs
alongside retail titles and requires a JB-enabled console (GoldHEN or equivalent).

> **Disclaimer.** OribusDM is a general-purpose download client. It ships with no
> content, hosts or links, and does not search for, index or recommend any source.
> You are responsible for the URLs you supply and for complying with the laws and
> terms of service that apply to you. The project does not condone piracy or
> copyright infringement.

---

## Building

### Requirements

* macOS or Linux with **clang** and **ld.lld**
* the **OpenOrbis PS4 Toolchain** (the Makefile finds it via `OO_PS4_TOOLCHAIN`,
  falling back to `~/OpenOrbis`)
* Python 3 only if you regenerate icons or the bitmap font

```bash
git clone https://github.com/onyekakaizer/OribusDM.git
cd OribusDM
export OO_PS4_TOOLCHAIN="$HOME/OpenOrbis"

make env                  # confirm toolchain, clang, LLD and source discovery
make distclean && make release
```

`make release` produces `OribusDM.pkg`, the background plugin at
`releases/OribusDM.prx`, and a versioned snapshot at
`releases/OribusDM-v1.0.33.pkg`. Validate it with the toolchain's own checker:

```bash
# macOS
~/OpenOrbis/bin/macos/PkgTool.Core pkg_validate OribusDM.pkg
# Linux
~/OpenOrbis/bin/linux/PkgTool.Core   pkg_validate OribusDM.pkg
```

Other useful targets: `make plugin` (rebuild `releases/OribusDM.prx`),
`make assets` (regenerate the full-bleed square `icon0` and the `pic0`/`pic1`
backgrounds), `make font` (rebuild the bitmap font header), `make clean` (keep the
package), `make distclean` (remove everything generated).

### Host test suite

The console-independent logic — PKG header/SFO parsing, the pull/push stream
relay, BGFT install-state mapping, the 35 ms stagger and retry jitter, 512 KiB
bisection and tail duplication, `storage_diag`
formatting, range partitioning, hedge policy, the 512 KiB coalescer, redirect
resolution, the HTML-for-binary guard, log tailing, saved-file sizes, `getfsstat`
mount matching, the state codec, URL sanitising, request framing, archive
extraction and free-space policy — plus the v1.0.22 **live hot-refresh** policy
(atomic URL/header swap, latch clearing, progress/claim preservation, HTML and
size rejection, `/api/status` serialization), the v1.0.23 **HTTP keep-alive**
state machine (origin matching, `conn_id` reuse across Range requests,
recreation on network error/EOF/host change), the v1.0.24 **async disk writer**
(concurrent out-of-order enqueueing, ascending batch sort/coalescing, the
128 MiB / 256-block ceiling, out-of-order writes with no contiguous frontier,
free-list reuse, `flush_and_stop` before close, durable watermarks, and
ENOSPC/error propagation), the 24-slot stagger/jitter bounds,
the **clean storage readout** (no `unavailable`, no `0 B free`), the v1.0.25
**remote-control / background-plugin** logic (`POST /api/pause|resume|cancel`
status codes and JSON, bundled-vs-installed PRX byte-diff planning,
single-instance PID lock arbitration, and the TV HUD client-mode JSON parser),
the v1.0.26 **saved-package install / auto-install** rules (safe path
resolution inside the console save roots, `..` and outside-root rejection,
missing/non-`.pkg` responses, `.oribusdm.conf` persistence, the one-shot
completion gate, and the `/api/status` settings fragment), and the v1.0.27
**PRX host guard**, the v1.0.28 **dual-section / diagnostic** behaviour
(`[SceShellUI]`/`[ShellUI]` generation, `.oribusdm_prx.log`
formatting/parsing), the v1.0.29 **universal registration** rules, the
v1.0.30 **warm standby / 128 MiB writer** release, the v1.0.31 **no-crash /
live-injection** release (`[NPXS20001]` / `[SceShellUI]` / `[ShellUI]`
generation with `[global]`/`[default]` purging and `.bak`, the strict
SceShellUI-only guard and its POD verdict state, injector `kinfo_proc`
PID resolution, the 35-byte `sceKernelLoadStartModule` stub, lock/injection
policy, HUD wording, and the flush-on-write breadcrumb log), and the v1.0.32
**throughput / expiry** release (the atomic 1.0 s raw speed meter including
mid-window rotation pauses, 750 ms / 45% median eviction with a 2-per-250 ms
stagger, 512 KiB bisection, ≤ 32 MiB endgame racing with three workers, the
8-socket HEAD-warmed standby pool, the 512 KiB window and 800 ms stall timeout,
the five-hop Range redirect policy, the three-strike expiry state and the
dotfile/`.part` filter in `GET /api/files`), and the v1.0.33 **discovery /
advisory** release (`sceKernelGetProcessName` and procfs `SceShellUI` PID scans,
the fresh-link telemetry policy with its 35% / 10 s / half-stream triggers and
reset, the single-log storage-miss gate, and `.log` visibility versus non-log
dotfile filtering) — builds and runs on a workstation under
`-DORIBUS_HOST_BUILD`:

```bash
/usr/bin/clang++ -std=c++17 -O1 -Iinclude -DORIBUS_HOST_BUILD \
    tools/host_test.cpp src/oribus.cpp src/archive_extractor.cpp \
    src/file_manager.cpp -o /tmp/oribus_host_test
/tmp/oribus_host_test
```

**1419 assertions across 54 host test groups.** Without an archive fixture the
extraction group is skipped (1406 assertions); to run all of them, generate the
fixture it expects:

```bash
python3 - <<'PY'
import zipfile
with zipfile.ZipFile("/tmp/oribus_fixture.zip", "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("hello.txt", "hello from oribus\n")
    z.writestr("nested/deep/answer.txt", "42\n")
    z.writestr("binary.bin", bytes(range(256)) * 390 + bytes(160))
    z.writestr("../oribus_evil.txt", "never escapes\n")
PY
/tmp/oribus_host_test /tmp/oribus_fixture.zip
```

A clean run ends with `ALL CHECKS PASSED (0 failures)`.

---

## Project layout

```
.
├── src/                    # engine, HTTP client, console UI, web server, PRX entry
├── include/                # project headers (+ vendored miniz.h)
├── assets/                 # generated OribusDM.prx bundled into the .pkg
├── tools/                  # host tests, PRX linker script, asset/font generators
├── docs/                   # screenshots and example boot/probe traces
├── sce_module/             # OpenOrbis runtime modules (libc, libSceFios2)
├── sce_sys/                # package metadata, icons, attribution screen
├── releases/               # validated .pkg snapshots + OribusDM.prx
├── Makefile
└── LICENSE
```

---

## Compatibility and limitations

* **Requires a JB-enabled PS4** (GoldHEN or equivalent) to install and run.
* **Background downloads require GoldHEN plugin loading.** The bundled PRX is
  auto-installed and registered under `[NPXS20001]`/`[SceShellUI]`/`[ShellUI]`.
  With plugin loading enabled, **no reboot is needed**: the app injects the PRX
  into the running `SceShellUI` on first launch (and again after an update). If
  GoldHEN's `ptrace`/debug permissions are unavailable, the injection breadcrumb
  says which stage was denied, the HUD shows it, and the next boot loads the
  plugin through `plugins.ini` instead. The app and the plugin never run two
  engines at once (single-instance lock).
* **The plugin lives inside SceShellUI.** A game with an unusually tight memory
  budget can still evict it; downloads resume from their `.state` sidecars when
  the plugin or app starts again. The app never loads the plugin into a game or
  into `ORBD00001` — that is the `CE-34878-0` path v1.0.31 removes.
* **ZIP only** on-console extraction. `.rar`/`.7z` are detected and refused —
  shipping a RAR decompressor in a homebrew PKG is a licensing minefield.
* **One download at a time.** The queue is sequential; 24 streams already saturate
  most links.
* **Direct PKG install depends on the firmware's BGFT path.** OribusDM loads
  `libSceBgft`/`libSceAppInstUtil` at runtime and registers the loopback stream;
  if a firmware refuses the registration (permission/unsupported), the same drop
  falls back to saving into `/data/pkg`. The browser tab must stay open while the
  console streams the package.
* **TLS certificate verification is intentionally relaxed.** Homebrew CDNs
  routinely use chains the console trust store does not ship, and the firmware can
  fault mid-handshake. OribusDM accepts the chain and relies on the user's source;
  do not use it for anything security-sensitive.
* **The web UI is LAN-only and unauthenticated.** It binds `0.0.0.0:8080`; anyone
  who can reach the console's LAN address can queue or delete downloads. Put it on
  a trusted network.

---

## Feedback & bug reports

Bug reports, HTTP oddities and feature ideas all go through GitHub Issues:

[**github.com/onyekakaizer/OribusDM/issues**](https://github.com/onyekakaizer/OribusDM/issues)

Two templates keep reports actionable: **bug report** (OribusDM version,
Wi-Fi/Ethernet, area, reproduction steps, HTTP status) and **feature request**
(problem, proposed solution, area). When filing:

* **Never paste copyrighted, paywalled or private links, session cookies or
  tokens.** A host name and an HTTP status code are enough; redact query strings.
* Attach the relevant tail of `/data/pkg/oribusdm.log` with personal data removed.
* Say whether the console was on **Wi-Fi or Ethernet**, and which OribusDM version
  you run (shown in the dashboard header and the web UI footer).

For security-sensitive reports, avoid opening a public issue — use the repository's
private vulnerability reporting instead.

---

## License

MIT — see [LICENSE](LICENSE). Bundled third-party components (miniz, the OpenOrbis
runtime modules and attribution screen) are documented in the same file.

---

## Support

If OribusDM is useful to you, you can support its development through GitHub
Sponsors:

[![Sponsor onyekakaizer](https://img.shields.io/badge/Sponsor-onyekakaizer-ea4aaa?logo=githubsponsors&logoColor=white)](https://github.com/sponsors/onyekakaizer)

[**→ github.com/sponsors/onyekakaizer**](https://github.com/sponsors/onyekakaizer)
