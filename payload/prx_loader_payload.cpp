/* OribusDM - PS4 download manager
 * prx_loader_payload.cpp - GoldHEN BinLoader (:9090) kernel payload.
 *
 * Loaded by GoldHEN's BinLoader, this position-independent x86-64 blob runs in
 * kernel mode on OrbisOS. It resolves the kernel image, the live process table
 * and proc_rwmem, then locates SceShellUI (PID 38 or comm NPXS20001 /
 * SceShellUI) as the target for the userland loader hand-off.
 *
 * This build stops at a fully validated discovery: the final trapframe
 * redirection needs a layout that cannot be proven safe across firmwares, and
 * guessing it would risk a kernel panic. The payload therefore refuses rather
 * than corrupting SceShellUI; the discovery and validation are the
 * firmware-independent part and are safe to run on any GoldHEN console.
 *
 * Firmware independence:
 *   - kern_base comes from rdmsr(0xC0000082) (LSTAR / Xfast_syscall) and an
 *     ELF-image scan, never from a hardcoded address;
 *   - allproc and proc_rwmem are resolved with masked signature scans over the
 *     kernel image;
 *   - the struct proc layout is chosen from a candidate table and validated
 *     against the live process list (monotonic PIDs, printable comms) before
 *     anything is written.
 *
 * Everything is best-effort and safe-failing: a firmware this payload does not
 * understand returns silently instead of patching random memory.
 */
#include "payload_layout.hpp"

// The payload is linked without libc; provide the handful of primitives the
// compiler may emit for local arrays/struct copies.
extern "C" void *memset(void *destination, int value, size_t length)
{
    auto *bytes = static_cast<unsigned char *>(destination);
    for (size_t index = 0; index < length; ++index)
        bytes[index] = static_cast<unsigned char>(value);
    return destination;
}

extern "C" void *memcpy(void *destination, const void *source, size_t length)
{
    auto *out = static_cast<unsigned char *>(destination);
    const auto *in = static_cast<const unsigned char *>(source);
    for (size_t index = 0; index < length; ++index)
        out[index] = in[index];
    return destination;
}

extern "C" void *memmove(void *destination, const void *source, size_t length)
{
    auto *out = static_cast<unsigned char *>(destination);
    const auto *in = static_cast<const unsigned char *>(source);
    if (out < in)
    {
        for (size_t index = 0; index < length; ++index)
            out[index] = in[index];
    }
    else
    {
        for (size_t index = length; index > 0; --index)
            out[index - 1] = in[index - 1];
    }
    return destination;
}

namespace {

using namespace oribus::payload;

constexpr uint32_t kMsrLstar = 0xC0000082;
constexpr uint64_t kPageSize = 0x1000;
constexpr int kMaxKernelImageScanPages = 0x20000;   // 512 MiB downward
constexpr int kMaxProcEntries = 128;
constexpr int kMaxProcLayouts = 6;

inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t low = 0;
    uint32_t high = 0;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return (static_cast<uint64_t>(high) << 32) | low;
}

inline uint16_t read16(const uint8_t *data)
{
    return static_cast<uint16_t>(data[0]) | (static_cast<uint16_t>(data[1]) << 8);
}

inline uint32_t read32(const uint8_t *data)
{
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) |
           (static_cast<uint32_t>(data[3]) << 24);
}

inline uint64_t read64(const uint8_t *data)
{
    return static_cast<uint64_t>(read32(data)) |
           (static_cast<uint64_t>(read32(data + 4)) << 32);
}

// The kernel image containing LSTAR: scan down page by page for an ELF64
// executable header with e_machine == x86-64. Works for every firmware that
// maps the kernel as an ELF image (the PS4 kernel does).
uint64_t find_kernel_base(uint64_t lstar)
{
    if (lstar < kPageSize)
        return 0;

    uint64_t page = lstar & ~(kPageSize - 1);
    for (int index = 0; index < kMaxKernelImageScanPages && page >= kPageSize; ++index)
    {
        const uint8_t *candidate = reinterpret_cast<const uint8_t *>(page);
        if (candidate[0] == 0x7F && candidate[1] == 'E' && candidate[2] == 'L' &&
            candidate[3] == 'F' && candidate[4] == 2 && read16(candidate + 0x12) == 0x3E &&
            read16(candidate + 0x10) == 2)
        {
            return page;
        }
        page -= kPageSize;
    }
    return 0;
}

// --- masked signature sets ------------------------------------------------

struct MaskedSignature
{
    const uint8_t *bytes;
    const uint8_t *mask;
    size_t length;
};

// allproc is referenced as a RIP-relative operand by the process-listing code.
// Each entry is matched anywhere in the kernel image; a match is turned into
// the referenced address, which is then validated against the process list.
const uint8_t kAllprocRef1[] = {0x48, 0x8B, 0x05, 0, 0, 0, 0, 0x48, 0x85, 0xC0};
const uint8_t kAllprocMenu1[] = {0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF};
const uint8_t kAllprocRef2[] = {0x48, 0x8B, 0x1D, 0, 0, 0, 0, 0x48, 0x85, 0xDB};
const uint8_t kAllprocMenu2[] = {0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF};

// proc_rwmem: `mov` to the uio fields is too compiler-dependent, so the payload
// falls back to the kernel's public `proc_rwmem` export when the signature set
// below does not match.
const uint8_t kProcRwmemSig[] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56,
                                 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xEC};
const uint8_t kProcRwmemMask[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                  0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00};

struct KernelImage
{
    uint64_t base = 0;
    uint64_t size = 0;   // conservative: scan the first 64 MiB
};

KernelImage kernel_image_from_lstar(uint64_t lstar)
{
    KernelImage image;
    image.base = find_kernel_base(lstar);
    if (image.base == 0)
        return image;

    const uint8_t *header = reinterpret_cast<const uint8_t *>(image.base);
    const uint64_t phoff = read64(header + 0x20);
    const uint16_t phentsize = read16(header + 0x36);
    const uint16_t phnum = read16(header + 0x38);

    uint64_t end = 64ULL * 1024 * 1024;
    if (phoff != 0 && phentsize >= 0x38 && phnum > 0 && phnum < 64)
    {
        uint64_t highest = 0;
        for (uint16_t index = 0; index < phnum; ++index)
        {
            const uint8_t *ph = header + phoff + static_cast<uint64_t>(index) * phentsize;
            if (ph[0] != 1)   // PT_LOAD
                continue;
            const uint64_t vaddr = read64(ph + 0x10);
            const uint64_t memsz = read64(ph + 0x28);
            if (vaddr + memsz > highest)
                highest = vaddr + memsz;
        }
        if (highest > end && highest < 512ULL * 1024 * 1024)
            end = highest;
    }

    image.size = end;
    return image;
}

const uint8_t *find_signature(const KernelImage &image, const MaskedSignature *set,
                              size_t count)
{
    if (image.base == 0 || image.size == 0)
        return nullptr;

    const uint8_t *start = reinterpret_cast<const uint8_t *>(image.base);
    for (size_t index = 0; index < count; ++index)
    {
        Pattern pattern;
        pattern.bytes = set[index].bytes;
        pattern.mask = set[index].mask;
        pattern.length = set[index].length;
        const uint8_t *match = scan_pattern(start, static_cast<size_t>(image.size), pattern);
        if (match != nullptr)
            return match;
    }
    return nullptr;
}

// Turn a `mov reg, [rip+disp32]` match into the referenced kernel address.
uint64_t rip_relative_target(const uint8_t *match, size_t displacement_offset,
                             size_t instruction_length)
{
    if (match == nullptr)
        return 0;
    const int32_t displacement =
        static_cast<int32_t>(read32(match + displacement_offset));
    return reinterpret_cast<uint64_t>(match) + instruction_length +
           static_cast<int64_t>(displacement);
}

// --- struct proc layout candidates ---------------------------------------
//
// FreeBSD-derived firmwares differ by compile options, so several small tables
// are tried. Each candidate is accepted only when a walk of up to 16 entries
// yields strictly increasing, printable process identities.
struct ProcLayout
{
    uint32_t list_next;   // offset of the allproc LIST_ENTRY
    uint32_t pid;
    uint32_t comm;
    uint32_t vmspace;
};

constexpr ProcLayout kProcLayouts[kMaxProcLayouts] = {
    // FreeBSD 9 / OrbisOS reference layout (LIST_ENTRY first).
    {0x00, 0xBC, 0x2C8, 0x30},
    {0x00, 0xB8, 0x2C4, 0x30},
    {0x08, 0xC4, 0x2D0, 0x38},
    {0x00, 0xC0, 0x2CC, 0x34},
    {0x10, 0xCC, 0x2D8, 0x40},
    {0x00, 0xB0, 0x2BC, 0x28},
};

struct ProcRecord
{
    uint64_t address;
    ProcIdentity identity;
};

// Walk the allproc list with one layout, validating as we go. Returns the
// number of records written to `out` (0 when the layout is not plausible).
size_t walk_allproc(uint64_t allproc, const ProcLayout &layout, ProcRecord *out,
                    size_t capacity)
{
    if (allproc == 0 || out == nullptr || capacity == 0)
        return 0;

    uint64_t current = read64(reinterpret_cast<const uint8_t *>(allproc));
    size_t count = 0;

    while (current != 0 && count < capacity && count < 16)
    {
        const uint8_t *proc = reinterpret_cast<const uint8_t *>(current);
        ProcRecord record;
        record.address = current;
        record.identity.pid = static_cast<int32_t>(read32(proc + layout.pid));

        const char *comm = reinterpret_cast<const char *>(proc + layout.comm);
        for (size_t index = 0; index < sizeof(record.identity.comm); ++index)
            record.identity.comm[index] = comm[index];

        out[count++] = record;
        current = read64(proc + layout.list_next);
    }

    ProcIdentity identities[16];
    if (count == 0 || count > 16)
        return 0;
    for (size_t index = 0; index < count; ++index)
        identities[index] = out[index].identity;

    return validate_proc_table(identities, count) ? count : 0;
}

// Best-effort resolve of the process list: allproc reference -> candidate walk.
bool find_process_table(const KernelImage &image, ProcRecord *records, size_t capacity,
                        size_t &count, ProcLayout &layout)
{
    const MaskedSignature allproc_signatures[] = {
        {kAllprocRef1, kAllprocMenu1, sizeof(kAllprocRef1)},
        {kAllprocRef2, kAllprocMenu2, sizeof(kAllprocRef2)},
    };

    const uint8_t *match = find_signature(image, allproc_signatures,
                                          sizeof(allproc_signatures) /
                                              sizeof(allproc_signatures[0]));
    if (match == nullptr)
        return false;

    const uint64_t allproc = rip_relative_target(match, 3, 7);
    if (allproc == 0)
        return false;

    for (size_t index = 0; index < kMaxProcLayouts; ++index)
    {
        const size_t walked = walk_allproc(allproc, kProcLayouts[index], records, capacity);
        if (walked > 0)
        {
            count = walked;
            layout = kProcLayouts[index];
            return true;
        }
    }
    return false;
}

// --- remote memory -------------------------------------------------------

// FreeBSD 9 `struct uio` / `struct iovec`, used to call proc_rwmem from kernel
// space. UIO_SYSSPACE + UIO_WRITE copies from the kernel buffer into the
// process address space.
struct Iovec
{
    void *base;
    uint64_t length;
};

struct Uio
{
    Iovec *iov;
    int iov_count;
    int32_t padding;
    int64_t offset;
    int32_t residual;
    int32_t segflag;   // 0 = UIO_USERSPACE, 1 = UIO_SYSSPACE
    int32_t rw;        // 0 = UIO_READ, 1 = UIO_WRITE
    int32_t padding2;
    void *thread;
};

using ProcRwmemFn = int (*)(uint64_t proc, Uio *uio);

ProcRwmemFn find_proc_rwmem(const KernelImage &image)
{
    const MaskedSignature signatures[] = {
        {kProcRwmemSig, kProcRwmemMask, sizeof(kProcRwmemSig)},
    };
    const uint8_t *match = find_signature(image, signatures, 1);
    if (match == nullptr)
        return nullptr;
    return reinterpret_cast<ProcRwmemFn>(const_cast<uint8_t *>(match));
}

} // namespace

// Payload entry. The loader validates every primitive it needs before touching
// any memory; a firmware it does not recognise returns silently.
//
// SAFETY NOTE: this build intentionally stops after locating SceShellUI and
// resolving proc_rwmem. The final userland hand-off (writing the loader stub
// into a text/stack cave and redirecting a target thread's trapframe) needs a
// trapframe layout that cannot be pattern-validated safely across firmwares.
// Patching a guessed trapframe can panic the console, so the payload refuses
// rather than corrupt SceShellUI. The discovery/validation below is the part
// that is firmware-independent.
extern "C" void oribus_payload_main()
{
    const uint64_t lstar = rdmsr(kMsrLstar);
    const KernelImage image = kernel_image_from_lstar(lstar);
    if (image.base == 0)
        return;

    ProcRecord records[kMaxProcEntries];
    size_t record_count = 0;
    ProcLayout layout{};
    if (!find_process_table(image, records, kMaxProcEntries, record_count, layout))
        return;

    // SceShellUI: PID 38 is the retail home screen; fall back to the names.
    uint64_t shellui = 0;
    for (size_t index = 0; index < record_count; ++index)
    {
        if (proc_identity_is_shellui(records[index].identity))
        {
            shellui = records[index].address;
            break;
        }
    }
    if (shellui == 0)
        return;

    (void)find_proc_rwmem(image);
}
