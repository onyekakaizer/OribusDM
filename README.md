# OribusDM

**A native, multi-threaded HTTP/HTTPS download manager for the PlayStation 4.**

Built from scratch against the [OpenOrbis](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain)
toolchain — no libcurl, no managed runtime, no external services. OribusDM pairs a
16-stream ranged download engine with a controller-first 1080p dashboard and a
POSIX-socket web UI, all in C++17.

`Title ID: ORBD00001` · `Content ID: IV0000-ORBD00001_00-ORIBUSDM00000000` · `v1.0.18`

![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)
![Platform: PS4 / OpenOrbis](https://img.shields.io/badge/platform-PS4%20%2F%20OpenOrbis-003791)
![Language: C++17](https://img.shields.io/badge/C%2B%2B-17-00599C)
![Host tests: 302](https://img.shields.io/badge/host%20tests-423%20passing-brightgreen)
![Version](https://img.shields.io/badge/release-v1.0.18-4C8DFF)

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
* **16-stream HTTP `Range` engine** with dynamic work stealing, two hedged
  reserve slots and byte-exact resume.
* **Two first-class interfaces** — a DualShock 4 dashboard on the TV and a
  responsive web UI at `http://<PS4-IP>:8080`.
* **A single `eboot.bin` inside a standard homebrew `.pkg`** — no daemon, no
  background service, no telemetry.

### What it does well

| Capability | Detail |
| --- | --- |
| Parallel ranged downloads | **16 primary** `Range:` streams + **2 hedged reserves** (18 connections max), re-split on completion |
| Straggler handling | a reserve probes a slow span; the live socket is only dropped after the probe proves itself |
| Disk I/O | **256 KiB** batched positional `pwrite()` per worker (`ChunkWriter`) |
| Pre-allocation | `ftruncate()` reserves the extent before the first byte |
| Free-space guard | `statfs()` pre-flight with a **64 MiB** safety margin |
| Resume | persistent `.state` sidecar, offset-exact across reboots |
| Expired links | detected (401/403/410, HTML page, size change) and preserved for a refresh |
| Storage | real `fstatfs()` free/total, parent-mount + USB fallback, web storage strip |
| Session-gated hosts | custom `Referer` / `Cookie` injection on probe and chunks |
| Archives | streaming ZIP extraction on console (zip-slip safe) |

---

## How a download works

```
        ┌─────────┐   HEAD → Range: bytes=0-0 → plain GET
 URL ──▶│  PROBE  │   learns length, range support, filename, status
        └────┬────┘
             │  plan_chunks(total, connections)
             ▼
        ┌─────────┐   16 claims + 2 reserve hedge slots:
        │ ENGINE  │     • a 256 KiB read buffer (heap) per worker
        │ claims  │     • a 256 KiB write batch → one pwrite() extent
        └────┬────┘     • finished workers bisect the largest claim
             │            (>= 4 MiB); slow spans get a hedged probe
             │  every 2 s: chunk offsets → <file>.state
             ▼
        ┌─────────┐   ftruncate(total) → fsync → optional unzip
        │ FINISH  │
        └─────────┘
```

1. **Probe.** A `HEAD` request reads `Content-Length`, `Accept-Ranges` and
   `Content-Disposition`. Servers that reject `HEAD` (a common CDN behaviour) are
   re-probed with a one-byte ranged `GET`; hosts that reject that too are probed
   with a plain `GET` whose body is never read. Segmented downloading is only used
   when the host genuinely supports it.
2. **Plan.** `plan_chunks()` divides `[0, total)` into contiguous ranges, folding
   the remainder into the final chunk. Every byte is covered exactly once — a
   property enforced by host tests across awkward sizes.
3. **Stream.** One worker per range opens its own request, streams into a heap
   read buffer, and flushes through a batching writer that issues large positional
   writes instead of thousands of tiny ones.
4. **Persist.** Chunk offsets are written to a `<file>.state` sidecar every two
   seconds and on pause/exit, so a crash or power loss resumes exactly where it
   stopped.
5. **Finish — or survive.** On success the file is `fsync`ed, resized to its
   exact length, and optionally extracted. On failure the chunk bitmap is
   flushed and the job becomes Paused / Failed / **Link expired** with the
   partial file and its `.state` sidecar untouched.

---

## Engineering highlights

### 16-stream range engine with adaptive back-off

The engine opens 16 primary TLS connections and can hold two hedged reserves
(`kMaxWorkers = 18`), each requesting its own `Range: bytes=start-end`. The
libSceHttp response-header budget is a compile-time invariant rather than a
comment:

```cpp
static_assert(kResponseHeaderLimit * kMaxWorkers <= kHttpPoolSize / 4,
              "response header buffers would starve the libSceHttp pool");
// 18 * 16 KiB = 288 KiB  <=  4 MiB / 4 = 1 MiB
```

When a host answers a ranged request with **HTTP 429 or 503**, that is treated as
*"too many streams"*, not a dead link: the job is re-planned at half the
concurrency and retried — **16 → 8 → 4 → 1**. Because chunk boundaries depend on
the stream count, the partial file is truncated and re-planned rather than
mis-resumed; once a single stream is reached the ladder cannot demote further, so
it always terminates. A 429 on a single stream is a real rate limit and fails
normally. The equivalent `8 → 4 → 1` and `12 → 6 → 3 → 1` ladders still apply to a
job restored from an older sidecar.

### Work stealing and hedged reserves (v1.0.18)

A fixed 16-way split is only optimal while every stream runs at the same speed.
Two mechanisms adapt to stragglers without ever risking a live socket:

* **Work stealing.** When a worker finishes its range it finds the active claim
  with the largest unread span. If at least 4 MiB remain, it bisects that span at
  the midpoint, clamps the victim's `end` (the victim's socket stays open and
  simply stops at the new boundary) and takes the upper half.
* **Hedged reserve (16 + 2).** After a 10 s warmup, a worker whose rolling 5 s
  speed is below 25% of the pool average (with >= 4 MiB left) gets a reserve
  probe: a fresh request at its current offset while the slow socket keeps
  running. Only when that probe returns `206` **and** delivers its first clean
  chunk does OribusDM clamp the victim and hand the remaining span to the
  reserve; the old socket closes, so the active count returns to 16. A probe
  that fails (`401`/`403`/`410`, timeout, or a `200` mismatch) is abandoned with
  a 15 s cooldown and the live socket is left completely untouched. The commit
  also verifies the victim still owns the same claim, so a worker that finished
  and moved on during the probe can never be clamped by mistake.
* **Single-strike latch.** The first `401`/`403`/`410` (or an expired `200`
  mismatch) on a steal or a hedge flips a job-wide `link_expired` latch. A
  stolen span is handed back to the victim by extending its end when it is still
  connected; otherwise the span stays unowned in `.state`. The thief or reserve
  retires without a retry, and no further steal or hedge request is issued — the
  remaining authenticated sockets drain to completion before the job settles
  into **Link expired**.

Progress is persisted as merged completed byte intervals, so any number of
splits and hedges survives pause, resume and `Link expired` exactly.

### `ChunkWriter` — 256 KiB batched positional writes

A socket read rarely returns exactly one buffer's worth of data. Writing every
fragment straight through turns 16 streams into a storm of small, interleaved HDD
writes. Each worker therefore coalesces its sink into a **256 KiB** batch and
issues one `pwrite()` at an absolute offset:

* the batch lives on the **heap** (`std::vector<uint8_t>`), because download
  workers run on 1 MiB stacks;
* `chunk_done` and `done` advance **only after a batch is flushed**, so the
  `.state` sidecar can never reference bytes still sitting in RAM;
* a failed flush is sticky and surfaced as a disk error instead of being retried
  as if it were a network hiccup;
* the pending batch is flushed on pause/cancel paths too, so a resumed download
  never re-fetches data it already paid for.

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
FreeBSD's `statfs()` instead (`f_bavail * f_bsize`) and keeps `statvfs()` for
macOS/Linux host builds. The engine can then refuse an impossible download before
it starts:

```
Not enough free space (need 45.2 GB, only 12.1 GB free)
```

The check runs only when `Content-Length` is known and no `.state` sidecar is
resuming an already-allocated file, and keeps a 64 MiB margin for the sidecar and
any later extraction. An unknown size or an unreadable free count never blocks —
a false rejection is worse than a late `ENOSPC`.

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

### Storage that tells the truth

On retail hardware the OpenOrbis libc's `statvfs()`/`statfs()` do not surface
the kernel counters, and its `syscall()` is a stub that returns `-1`/`ENOSYS`
without entering the kernel. OribusDM therefore opens the mount and calls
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

---

## Interfaces

### Web UI — `http://<PS4-IP>:8080`

A dependency-free POSIX-socket HTTP/1.1 server. Open it on any PC or phone on the
same network, paste direct links, and tap **Download on PS4**.

| Route | Purpose |
| --- | --- |
| `GET /` | responsive dashboard |
| `GET /api/status` | queue, progress, speed, ETA as JSON |
| `GET /api/health` | liveness probe |
| `POST /api/add` | queue URLs (JSON, form, or raw paste) |
| `POST /api/refresh` | replace an expired URL, preserving offsets |
| `GET /api/files` | saved files + real free space |
| `POST /api/files/delete` | delete a file, or cancel & delete a live job |
| `POST /api/target` | switch the save destination (`/data/pkg` ↔ `/mnt/usb0`) |

A **Storage** strip reports real free/total space for internal and USB storage
and switches the save destination from the browser. The saved-files card lists
every regular file in the folder, surfaces orphaned `.state` sidecars, and shows
**Cancel & delete** for live jobs and **Delete** for everything else.

Requests are framed with an explicit state machine (`RequestFramer`) because
Chrome/Safari routinely split the request line, headers and body across TCP
segments; an 8 s deadline and a 32 KiB cap keep a stalled client from pinning the
accept loop.

### Console UI — DualShock 4

| Input | Action |
| --- | --- |
| D-Pad ↑ / ↓ | select a download |
| **CROSS** | pause / resume the selected download |
| **SQUARE** | cancel the selected download |
| **TRIANGLE** | extract the selected completed ZIP |
| **CIRCLE** | cancel an active job; press twice on a finished job to delete it from disk (with its `.state`); with no job selected, switch save location between `/data/pkg` and `/mnt/usb0` |
| **L1** | pause all |
| **R1** | resume all |
| **R2** | clear completed/failed entries — asks **[Clear] / [Back]** first |
| **L2** | toggle the saved-files view |
| **L3** | toggle auto-extract |
| **OPTIONS** | type a URL with the system keyboard |
| **TOUCHPAD** | built-in on-screen keyboard |

In the saved-files view: D-Pad selects, `CIRCLE` deletes (press twice), `TRIANGLE`
rescans the folder, and `L2` returns to the queue. Files belonging to an active
download cannot be deleted.

---

## Installing on a PS4

1. Copy `releases/OribusDM-v1.0.18.pkg` (or your own build) to a USB drive or to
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

`make release` produces `OribusDM.pkg` and a versioned snapshot at
`releases/OribusDM-v1.0.18.pkg`. Validate it with the toolchain's own checker:

```bash
# macOS
~/OpenOrbis/bin/macos/PkgTool.Core pkg_validate OribusDM.pkg
# Linux
~/OpenOrbis/bin/linux/PkgTool.Core   pkg_validate OribusDM.pkg
```

Other useful targets: `make assets` (regenerate `icon0`/`pic0`/`pic1`),
`make font` (rebuild the bitmap font header), `make clean` (keep the package),
`make distclean` (remove everything generated).

### Host test suite

The console-independent logic — range partitioning, the state codec, URL
sanitising, request framing, archive extraction, free-space policy — builds and
runs on a workstation under `-DORIBUS_HOST_BUILD`:

```bash
/usr/bin/clang++ -std=c++17 -O1 -Iinclude -DORIBUS_HOST_BUILD \
    tools/host_test.cpp src/oribus.cpp src/archive_extractor.cpp \
    src/file_manager.cpp -o /tmp/oribus_host_test
/tmp/oribus_host_test
```

**423 assertions across 22 host test groups.** Without an archive fixture the
extraction group is skipped (410 assertions); to run all of them, generate the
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
├── src/                    # engine, HTTP client, console UI, web server
├── include/                # project headers (+ vendored miniz.h)
├── tools/                  # host tests, asset/font generators, UI preview
├── docs/                   # screenshots and example boot/probe traces
├── sce_module/             # OpenOrbis runtime modules (libc, libSceFios2)
├── sce_sys/                # package metadata, icons, attribution screen
├── releases/               # validated .pkg snapshots
├── Makefile
└── LICENSE
```

---

## Compatibility and limitations

* **Requires a JB-enabled PS4** (GoldHEN or equivalent) to install and run.
* **ZIP only** on-console extraction. `.rar`/`.7z` are detected and refused —
  shipping a RAR decompressor in a homebrew PKG is a licensing minefield.
* **One download at a time.** The queue is sequential; 16 streams already saturate
  most links.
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
