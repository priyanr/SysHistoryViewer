#include "app.h"
#include <winternl.h>

// In ntdll, but missing from the mingw headers.
NTSYSAPI NTSTATUS NTAPI RtlGetCompressionWorkSpaceSize(USHORT format, ULONG *compress_size, ULONG *fragment_size);
NTSYSAPI NTSTATUS NTAPI RtlCompressBuffer(USHORT format, const UCHAR *src, ULONG src_size, UCHAR *dst, ULONG dst_size,
                                          ULONG chunk_size, ULONG *packed_size, void *workspace);
NTSYSAPI NTSTATUS NTAPI RtlDecompressBufferEx(USHORT format, UCHAR *dst, ULONG dst_size, const UCHAR *src, ULONG src_size,
                                              ULONG *unpacked_size, void *workspace);

// A .syshist file, little-endian: FileHeader, blocks, index.
//   block: BlockHeader, SampleSummary[sample_count], packed bytes; every block but the last has BLOCK_SAMPLES
//   index: IndexHeader, SampleSummary[sample_count], ULONGLONG file offset of each block
// Unpacked, a block is its samples one after the other. Each sample is a list of operations ended by OP_END;
// numbers are varints (7 bits per byte, low bits first). A block starts with no processes, so it can be read
// without the blocks before it. A started process gets the next slot number of the block, from 0.
//   OP_END
//   OP_STARTED  pid, created, name length, name (UTF-8), cpu, memory_kb
//   OP_EXITED   slot gap
//   2 + slot gap (3 and up): cpu, change of memory_kb as zigzag (0, -1, 1, -2, ...)
// A slot gap is the distance from the slot of the previous exit or change in this sample, which starts at -1.
enum { OP_END, OP_STARTED, OP_EXITED };
enum { BLOCK_SAMPLES = 60 };

#define FILE_MAGIC 0x5453494853595331ull  // "1SYSHIST"
#define BLOCK_MAGIC 0x4B434C42            // "BLCK"
#define INDEX_MAGIC 0x58444E49            // "INDX"

typedef struct {
    ULONGLONG magic;
    ULONGLONG started;          // FILETIME, UTC
    ULONGLONG memory_total_kb;
    ULONGLONG index_offset;     // 0 until the recording is finished; then the blocks are found one by one
    DWORD cores;
    DWORD reserved;
} FileHeader;

typedef struct {
    DWORD magic, sample_count;
    DWORD raw_size, packed_size;  // equal: the bytes are stored without compression
} BlockHeader;

typedef struct {
    DWORD magic, sample_count, block_count, reserved;
} IndexHeader;

// Samples on their way to the file.
typedef struct Block {
    struct Block *next;
    int sample_count;
    SampleSummary summaries[BLOCK_SAMPLES];
    BYTE *raw;
    DWORD raw_size, raw_cap;
} Block;

// A process of the open block, with the values last written for it.
typedef struct {
    ULONGLONG created;
    DWORD pid;
    DWORD memory_kb, new_memory_kb;
    unsigned short cpu, new_cpu;
    int alive, seen;
} Slot;

static struct {
    SRWLOCK lock;               // guards everything up to `written`
    CONDITION_VARIABLE changed; // a block was queued, or `stopping` was set
    int recording;              // samples are accepted
    int stopping;               // no more blocks will be queued
    Block *open, *queue_head, *queue_tail;
    ULONGLONG written;          // bytes in the file

    HANDLE thread;              // UI thread only

    // Sampling thread only, under the lock.
    Slot *slots;                // of the open block
    int slot_count, slot_cap;

    // Writer thread only, once it runs.
    HWND notify;
    HANDLE file;
    FileHeader header;
    ULONGLONG offset;           // end of the last complete block
    SampleSummary *summaries;   // for the index: reserved address space, committed as it fills
    ULONGLONG *block_offsets;   // the same
    DWORD summary_count, block_count;
} rec;

// ---- encoding, on the sampling thread --------------------------------------------------------

static BYTE *put_number(BYTE *p, ULONGLONG v)
{
    for (; v >= 0x80; v >>= 7)
        *p++ = (BYTE)(v | 0x80);
    *p++ = (BYTE)v;
    return p;
}

// Buffer of at least `need` bytes with the first `used` bytes of `old`, which is freed when it is replaced.
static void *grow(void *old, SIZE_T used, SIZE_T need)
{
    void *p = heap_alloc(need);
    if (old) {
        CopyMemory(p, old, used);
        HeapFree(GetProcessHeap(), 0, old);
    }
    return p;
}

static void encode_sample(Block *b, const Sample *s)
{
    if (rec.slot_count + s->process_count > rec.slot_cap) {
        rec.slot_cap = rec.slot_count + s->process_count + 256;
        rec.slots = grow(rec.slots, rec.slot_count * sizeof(Slot), rec.slot_cap * sizeof(Slot));
    }
    // Most bytes one sample can take: every known slot changed or exited, and every process started.
    DWORD most = 1 + (DWORD)rec.slot_count * 13;
    for (int i = 0; i < s->process_count; i++)
        most += 29 + 3 * s->processes[i].name_len;
    if (b->raw_size + most > b->raw_cap) {
        b->raw_cap = (b->raw_size + most) * 3 / 2;
        b->raw = grow(b->raw, b->raw_size, b->raw_cap);
    }

    BYTE *p = b->raw + b->raw_size;
    int known = rec.slot_count, search = 0;
    for (int i = 0; i < s->process_count; i++) {
        const ProcessUsage *u = &s->processes[i];
        // Processes come in the same order every time, so the search nearly always hits at once.
        Slot *slot = NULL;
        for (int j = 0; j < known && !slot; j++) {
            Slot *candidate = &rec.slots[(search + j) % known];
            if (candidate->pid == u->pid && candidate->created == u->created && candidate->alive) {
                slot = candidate;
                search = (search + j + 1) % known;
            }
        }
        if (slot) {
            slot->new_cpu = u->cpu;
            slot->new_memory_kb = u->memory_kb;
            slot->seen = 1;
            continue;
        }
        rec.slots[rec.slot_count++] = (Slot){u->created, u->pid, u->memory_kb, u->memory_kb, u->cpu, u->cpu, 1, 1};
        p = put_number(p, OP_STARTED);
        p = put_number(p, u->pid);
        p = put_number(p, u->created);
        char name[1024];
        int name_len = WideCharToMultiByte(CP_UTF8, 0, s->names + u->name_start, u->name_len, name, sizeof name, NULL, NULL);
        p = put_number(p, (ULONGLONG)name_len);
        CopyMemory(p, name, (SIZE_T)name_len);
        p = put_number(p + name_len, u->cpu);
        p = put_number(p, u->memory_kb);
    }

    int last = -1;
    for (int i = 0; i < rec.slot_count; i++) {
        Slot *slot = &rec.slots[i];
        if (!slot->alive)
            continue;
        if (!slot->seen) {
            p = put_number(p, OP_EXITED);
            p = put_number(p, (ULONGLONG)(i - last));
            last = i;
            slot->alive = 0;
        } else if (slot->new_cpu != slot->cpu || slot->new_memory_kb != slot->memory_kb) {
            LONGLONG change = (LONGLONG)slot->new_memory_kb - slot->memory_kb;
            p = put_number(p, (ULONGLONG)(2 + i - last));
            p = put_number(p, slot->new_cpu);
            p = put_number(p, change < 0 ? (ULONGLONG)(-change) * 2 - 1 : (ULONGLONG)change * 2);
            last = i;
            slot->cpu = slot->new_cpu;
            slot->memory_kb = slot->new_memory_kb;
        }
        slot->seen = 0;
    }
    p = put_number(p, OP_END);
    b->raw_size = (DWORD)(p - b->raw);
    b->summaries[b->sample_count++] = (SampleSummary){s->time, (DWORD)s->memory_used_kb, (DWORD)s->cpu};
}

// Hands the open block to the writer thread. Called with the lock held.
static void queue_open_block(void)
{
    if (!rec.open)
        return;
    if (rec.queue_tail)
        rec.queue_tail->next = rec.open;
    else
        rec.queue_head = rec.open;
    rec.queue_tail = rec.open;
    rec.open = NULL;
    WakeConditionVariable(&rec.changed);
}

void history_add(const Sample *s)
{
    AcquireSRWLockExclusive(&rec.lock);
    if (rec.recording) {
        if (!rec.open) {
            rec.open = heap_alloc(sizeof *rec.open);
            ZeroMemory(rec.open, sizeof *rec.open);
            rec.slot_count = 0;
        }
        encode_sample(rec.open, s);
        if (rec.open->sample_count == BLOCK_SAMPLES)
            queue_open_block();
    }
    ReleaseSRWLockExclusive(&rec.lock);
}

// ---- writing, on the writer thread -----------------------------------------------------------

// Writes at the current position. Returns 0 or the Windows error.
static DWORD write_bytes(const void *bytes, DWORD size)
{
    DWORD written;
    if (!WriteFile(rec.file, bytes, size, &written, NULL))
        return GetLastError();
    return written == size ? 0 : ERROR_DISK_FULL;
}

static void *commit(void *p, SIZE_T size)
{
    if (!VirtualAlloc(p, size, MEM_COMMIT, PAGE_READWRITE))  // does nothing to pages that already are
        fatal(L"Allocating memory");
    return p;
}

static DWORD write_block(const Block *b)
{
    // Working memory only exists while a block is packed, once a minute.
    ULONG workspace_size, fragment_size, packed_size;
    const USHORT format = COMPRESSION_FORMAT_XPRESS_HUFF | COMPRESSION_ENGINE_STANDARD;
    RtlGetCompressionWorkSpaceSize(format, &workspace_size, &fragment_size);
    SIZE_T head_size = sizeof(BlockHeader) + (SIZE_T)b->sample_count * sizeof(SampleSummary);
    BYTE *out = VirtualAlloc(NULL, head_size + b->raw_size + 15 + workspace_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!out)
        fatal(L"Allocating memory");
    BYTE *packed = out + head_size;
    // Fails when the result would not be smaller.
    if (RtlCompressBuffer(format, b->raw, b->raw_size, packed, b->raw_size, 4096, &packed_size,
                          (void *)(((ULONG_PTR)packed + b->raw_size + 15) & ~(ULONG_PTR)15)) < 0 ||
        packed_size >= b->raw_size) {
        CopyMemory(packed, b->raw, b->raw_size);
        packed_size = b->raw_size;
    }
    *(BlockHeader *)out = (BlockHeader){BLOCK_MAGIC, (DWORD)b->sample_count, b->raw_size, packed_size};
    CopyMemory(out + sizeof(BlockHeader), b->summaries, (SIZE_T)b->sample_count * sizeof(SampleSummary));

    DWORD size = (DWORD)head_size + packed_size;
    DWORD error = write_bytes(out, size);
    if (!error && !FlushFileBuffers(rec.file))  // so that a power cut only costs the open block
        error = GetLastError();
    VirtualFree(out, 0, MEM_RELEASE);
    if (error)
        return error;

    commit(rec.summaries, (rec.summary_count + (SIZE_T)b->sample_count) * sizeof(SampleSummary));
    CopyMemory(rec.summaries + rec.summary_count, b->summaries, (SIZE_T)b->sample_count * sizeof(SampleSummary));
    rec.summary_count += (DWORD)b->sample_count;
    commit(rec.block_offsets, (rec.block_count + (SIZE_T)1) * sizeof(ULONGLONG));
    rec.block_offsets[rec.block_count++] = rec.offset;
    rec.offset += size;
    return 0;
}

static DWORD write_index(void)
{
    IndexHeader index = {INDEX_MAGIC, rec.summary_count, rec.block_count};
    DWORD error = write_bytes(&index, sizeof index);
    if (!error)
        error = write_bytes(rec.summaries, rec.summary_count * sizeof(SampleSummary));
    if (!error)
        error = write_bytes(rec.block_offsets, rec.block_count * sizeof(ULONGLONG));
    // The header points to the index only once the index is safely on disk.
    if (!error && !FlushFileBuffers(rec.file))
        error = GetLastError();
    if (error)
        return error;
    rec.header.index_offset = rec.offset;
    SetFilePointerEx(rec.file, (LARGE_INTEGER){.QuadPart = 0}, NULL, FILE_BEGIN);
    return write_bytes(&rec.header, sizeof rec.header);
}

static DWORD WINAPI writer_thread(void *unused)
{
    (void)unused;
    DWORD error = 0;
    for (;;) {
        AcquireSRWLockExclusive(&rec.lock);
        if (error) {
            rec.recording = 0;
            rec.stopping = 1;
            queue_open_block();
        }
        while (!rec.queue_head && !rec.stopping)
            SleepConditionVariableSRW(&rec.changed, &rec.lock, INFINITE, 0);
        Block *b = rec.queue_head;
        if (b) {
            rec.queue_head = b->next;
            if (!rec.queue_head)
                rec.queue_tail = NULL;
        }
        ReleaseSRWLockExclusive(&rec.lock);
        if (!b)
            break;
        if (!error)  // after an error the remaining blocks are only freed
            error = write_block(b);
        AcquireSRWLockExclusive(&rec.lock);
        rec.written = rec.offset;
        ReleaseSRWLockExclusive(&rec.lock);
        HeapFree(GetProcessHeap(), 0, b->raw);
        HeapFree(GetProcessHeap(), 0, b);
    }

    if (error) {
        // Drop the part of a block that did fit; the blocks before it stay readable without an index.
        SetFilePointerEx(rec.file, (LARGE_INTEGER){.QuadPart = (LONGLONG)rec.offset}, NULL, FILE_BEGIN);
        SetEndOfFile(rec.file);
    } else {
        error = write_index();
    }
    CloseHandle(rec.file);
    VirtualFree(rec.summaries, 0, MEM_RELEASE);
    VirtualFree(rec.block_offsets, 0, MEM_RELEASE);
    PostMessageW(rec.notify, WM_APP_SAVED, error, 0);
    return 0;
}

// ---- called by the UI ------------------------------------------------------------------------

DWORD history_start(const wchar_t *path, HWND notify)
{
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return GetLastError();

    MEMORYSTATUSEX memory = {sizeof memory};
    GlobalMemoryStatusEx(&memory);
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    rec.notify = notify;
    rec.file = file;
    rec.header = (FileHeader){FILE_MAGIC, ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime,
                              memory.ullTotalPhys / 1024, 0, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)};
    DWORD error = write_bytes(&rec.header, sizeof rec.header);
    if (error) {
        CloseHandle(file);
        return error;
    }
    rec.offset = rec.written = sizeof rec.header;
    rec.summary_count = rec.block_count = 0;
    // Address space only, enough for 2 years at one sample a second.
    rec.summaries = VirtualAlloc(NULL, 1u << 30, MEM_RESERVE, PAGE_READWRITE);
    rec.block_offsets = VirtualAlloc(NULL, 1u << 24, MEM_RESERVE, PAGE_READWRITE);
    if (!rec.summaries || !rec.block_offsets)
        fatal(L"Reserving memory");
    rec.stopping = 0;
    rec.thread = CreateThread(NULL, 0, writer_thread, NULL, 0, NULL);
    if (!rec.thread)
        fatal(L"CreateThread");
    AcquireSRWLockExclusive(&rec.lock);
    rec.recording = 1;
    ReleaseSRWLockExclusive(&rec.lock);
    return 0;
}

void history_stop(void)
{
    AcquireSRWLockExclusive(&rec.lock);
    rec.recording = 0;
    rec.stopping = 1;
    queue_open_block();
    WakeConditionVariable(&rec.changed);
    ReleaseSRWLockExclusive(&rec.lock);
}

void history_wait(DWORD timeout_ms)
{
    WaitForSingleObject(rec.thread, timeout_ms);
    CloseHandle(rec.thread);
}

ULONGLONG history_bytes_written(void)
{
    AcquireSRWLockShared(&rec.lock);
    ULONGLONG written = rec.written;
    ReleaseSRWLockShared(&rec.lock);
    return written;
}

// ---- reading, on the UI thread ---------------------------------------------------------------
// The file may be cut off, damaged or not a recording at all: nothing read from it is trusted.

enum { MAX_RAW_SIZE = 16 * 1024 * 1024 };  // a real block is far below 1 MB

static int read_at(HANDLE file, ULONGLONG offset, void *out, DWORD size)
{
    OVERLAPPED at = {.Offset = (DWORD)offset, .OffsetHigh = (DWORD)(offset >> 32)};
    DWORD read;
    return ReadFile(file, out, size, &read, &at) && read == size;
}

static int read_block_header(HANDLE file, ULONGLONG offset, ULONGLONG file_size, BlockHeader *b)
{
    return offset + sizeof *b <= file_size && read_at(file, offset, b, sizeof *b) && b->magic == BLOCK_MAGIC &&
           b->sample_count >= 1 && b->sample_count <= BLOCK_SAMPLES && b->raw_size <= MAX_RAW_SIZE &&
           b->packed_size <= b->raw_size &&
           offset + sizeof *b + b->sample_count * sizeof(SampleSummary) + b->packed_size <= file_size;
}

static int read_index(Recording *r, ULONGLONG offset, ULONGLONG file_size)
{
    IndexHeader index;
    if (offset >= file_size || !read_at(r->file, offset, &index, sizeof index) || index.magic != INDEX_MAGIC ||
        !index.sample_count || index.block_count != (index.sample_count + (ULONGLONG)BLOCK_SAMPLES - 1) / BLOCK_SAMPLES)
        return 0;
    ULONGLONG summaries_size = index.sample_count * (ULONGLONG)sizeof(SampleSummary);
    ULONGLONG offsets_size = index.block_count * (ULONGLONG)sizeof(ULONGLONG);
    offset += sizeof index;
    if (offset + summaries_size + offsets_size != file_size || summaries_size > MAXDWORD)
        return 0;
    r->sample_count = index.sample_count;
    return read_at(r->file, offset, r->samples, (DWORD)summaries_size) &&
           read_at(r->file, offset + summaries_size, r->block_offsets, (DWORD)offsets_size);
}

// For a recording that was not finished: collects the same from the blocks, up to the first incomplete one.
static void read_block_summaries(Recording *r, ULONGLONG file_size)
{
    ULONGLONG offset = sizeof(FileHeader);
    BlockHeader b;
    r->sample_count = 0;
    while (r->sample_count % BLOCK_SAMPLES == 0 && read_block_header(r->file, offset, file_size, &b) &&
           read_at(r->file, offset + sizeof b, r->samples + r->sample_count, b.sample_count * sizeof(SampleSummary))) {
        r->block_offsets[r->sample_count / BLOCK_SAMPLES] = offset;
        r->sample_count += b.sample_count;
        offset += sizeof b + b.sample_count * sizeof(SampleSummary) + b.packed_size;
    }
}

DWORD history_open(const wchar_t *path, Recording *r)
{
    *r = (Recording){0};
    r->file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (r->file == INVALID_HANDLE_VALUE)
        return GetLastError();
    LARGE_INTEGER size;
    FileHeader header;
    if (!GetFileSizeEx(r->file, &size) || !read_at(r->file, 0, &header, sizeof header) || header.magic != FILE_MAGIC ||
        !header.memory_total_kb) {
        CloseHandle(r->file);
        return ERROR_INVALID_DATA;
    }
    // Every summary and block offset is in the file too, so its size is enough for them. Untouched pages cost nothing.
    ULONGLONG file_size = (ULONGLONG)size.QuadPart;
    r->samples = VirtualAlloc(NULL, 2 * file_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!r->samples) {
        // The file decides the size, so a huge or damaged one must not end the app.
        DWORD error = GetLastError();
        CloseHandle(r->file);
        return error;
    }
    r->block_offsets = (ULONGLONG *)((BYTE *)r->samples + (file_size & ~(ULONGLONG)7));
    r->memory_total_kb = header.memory_total_kb;
    if (!header.index_offset || !read_index(r, header.index_offset, file_size))
        read_block_summaries(r, file_size);
    if (!r->sample_count) {
        history_close(r);
        return ERROR_INVALID_DATA;
    }
    for (DWORD i = 0; i < r->sample_count; i++) {
        SampleSummary *s = &r->samples[i];
        if (s->cpu > CPU_FULL)
            s->cpu = CPU_FULL;
        if (s->memory_used_kb > r->memory_total_kb)
            s->memory_used_kb = (DWORD)r->memory_total_kb;
    }
    return 0;
}

void history_close(Recording *r)
{
    CloseHandle(r->file);
    VirtualFree(r->samples, 0, MEM_RELEASE);
    if (r->slots)
        HeapFree(GetProcessHeap(), 0, r->slots);
    *r = (Recording){0};
}

// A process of the block being decoded; its name points into the unpacked block.
typedef struct DecodedSlot {
    ULONGLONG created;
    const BYTE *name;
    DWORD pid, memory_kb;
    unsigned short name_len, cpu;
    int alive;
} DecodedSlot;

static int load_block(Recording *r, DWORD block)
{
    if (r->raw_size && r->raw_block == block)
        return 1;
    LARGE_INTEGER size;
    BlockHeader b;
    ULONGLONG offset = r->block_offsets[block];
    DWORD expected = r->sample_count - block * BLOCK_SAMPLES;
    if (!GetFileSizeEx(r->file, &size) || offset > (ULONGLONG)size.QuadPart ||
        !read_block_header(r->file, offset, (ULONGLONG)size.QuadPart, &b) ||
        b.sample_count != (expected < BLOCK_SAMPLES ? expected : BLOCK_SAMPLES))
        return 0;

    if (!r->slots || b.raw_size > r->raw_cap) {
        // One buffer: slots, workspace, packed bytes, unpacked bytes. A started process takes at least 6 bytes, which
        // limits the slots. The workspace stays 16-byte aligned: heap blocks are, and a slot is 32 bytes.
        ULONG workspace_size, fragment_size;
        RtlGetCompressionWorkSpaceSize(COMPRESSION_FORMAT_XPRESS_HUFF, &workspace_size, &fragment_size);
        if (r->slots)
            HeapFree(GetProcessHeap(), 0, r->slots);
        SIZE_T slots_size = (b.raw_size / 6 + 1) * sizeof(DecodedSlot);
        r->slots = heap_alloc(slots_size + workspace_size + 2 * (SIZE_T)b.raw_size);
        r->raw = (BYTE *)r->slots + slots_size + workspace_size + b.raw_size;
        r->raw_cap = b.raw_size;
    }
    r->raw_size = 0;  // until the new block is complete
    offset += sizeof b + b.sample_count * sizeof(SampleSummary);
    int ok;
    if (b.packed_size == b.raw_size) {
        ok = read_at(r->file, offset, r->raw, b.raw_size);
    } else {
        ULONG unpacked_size = 0;
        BYTE *packed = r->raw - r->raw_cap;
        ok = read_at(r->file, offset, packed, b.packed_size) &&
             RtlDecompressBufferEx(COMPRESSION_FORMAT_XPRESS_HUFF, r->raw, b.raw_size, packed, b.packed_size,
                                   &unpacked_size, r->slots + r->raw_cap / 6 + 1) >= 0 &&
             unpacked_size == b.raw_size;
    }
    if (ok) {
        r->raw_size = b.raw_size;
        r->raw_block = block;
    }
    return ok;
}

// Moves *p past one number. At `end`, *p becomes NULL and stays NULL.
static ULONGLONG get_number(const BYTE **p, const BYTE *end)
{
    ULONGLONG v = 0;
    for (int shift = 0; *p && shift < 64; shift += 7) {
        if (*p == end)
            break;
        BYTE b = *(*p)++;
        v |= (ULONGLONG)(b & 0x7F) << shift;
        if (b < 0x80)
            return v;
    }
    *p = NULL;
    return 0;
}

// Applies the operations of one sample at *p to `slots`. Damaged bytes make *p NULL.
static void decode_sample(const BYTE **p, const BYTE *end, DecodedSlot *slots, DWORD *slot_count)
{
    ULONGLONG op, last = (ULONGLONG)-1;
    while ((op = get_number(p, end)) != OP_END) {
        if (op == OP_STARTED) {
            DecodedSlot s = {.alive = 1};
            s.pid = (DWORD)get_number(p, end);
            s.created = get_number(p, end);
            ULONGLONG name_len = get_number(p, end);
            if (!*p || name_len > (ULONGLONG)(end - *p) || name_len > 0xFFFF) {
                *p = NULL;
                return;
            }
            s.name = *p;
            s.name_len = (unsigned short)name_len;
            *p += name_len;
            ULONGLONG cpu = get_number(p, end);
            s.cpu = (unsigned short)(cpu < CPU_FULL ? cpu : CPU_FULL);
            s.memory_kb = (DWORD)get_number(p, end);
            if (!*p)
                return;
            slots[(*slot_count)++] = s;
            continue;
        }
        last += op == OP_EXITED ? get_number(p, end) : op - 2;
        if (!*p || last >= *slot_count) {
            *p = NULL;
            return;
        }
        DecodedSlot *s = &slots[last];
        if (op == OP_EXITED) {
            s->alive = 0;
            continue;
        }
        ULONGLONG cpu = get_number(p, end), change = get_number(p, end);
        s->cpu = (unsigned short)(cpu < CPU_FULL ? cpu : CPU_FULL);
        s->memory_kb += (DWORD)(change & 1 ? (ULONGLONG)0 - (change + 1) / 2 : change / 2);
    }
}

void history_read_process(Recording *r, DWORD pid, ULONGLONG created, ProcessPoint *points)
{
    for (DWORD first = 0; first < r->sample_count; first += BLOCK_SAMPLES) {
        DWORD samples = r->sample_count - first < BLOCK_SAMPLES ? r->sample_count - first : BLOCK_SAMPLES;
        const BYTE *p = NULL, *end = NULL;
        DWORD slot_count = 0, slot = 0;
        if (load_block(r, first / BLOCK_SAMPLES)) {
            p = r->raw;
            end = p + r->raw_size;
        }
        DecodedSlot *slots = r->slots;
        for (DWORD i = 0; i < samples; i++) {
            if (p)
                decode_sample(&p, end, slots, &slot_count);
            // A process keeps its slot for the whole block, so the search carries on where it ended.
            while (slot < slot_count && (slots[slot].pid != pid || slots[slot].created != created))
                slot++;
            points[first + i] = p && slot < slot_count && slots[slot].alive
                                    ? (ProcessPoint){slots[slot].memory_kb, slots[slot].cpu}
                                    : (ProcessPoint){0, PROCESS_ABSENT};
        }
    }
}

Sample *history_read_or_null(Recording *r, DWORD index)
{
    if (!load_block(r, index / BLOCK_SAMPLES))
        return NULL;
    const BYTE *p = r->raw, *end = r->raw + r->raw_size;
    DecodedSlot *slots = r->slots;
    DWORD slot_count = 0;
    for (DWORD i = 0; p && i <= index % BLOCK_SAMPLES; i++)
        decode_sample(&p, end, slots, &slot_count);
    if (!p)
        return NULL;

    int count = 0;
    SIZE_T name_chars = 0;  // UTF-16 never needs more units than UTF-8 bytes
    for (DWORD i = 0; i < slot_count; i++) {
        count += slots[i].alive;
        name_chars += slots[i].alive ? slots[i].name_len : 0;
    }
    Sample *s = heap_alloc(sizeof *s + (SIZE_T)count * sizeof(ProcessUsage) + name_chars * sizeof(wchar_t));
    const SampleSummary *summary = &r->samples[index];
    *s = (Sample){summary->time, r->memory_total_kb, summary->memory_used_kb, 0, (int)summary->cpu, count};
    s->processes = (ProcessUsage *)(s + 1);
    s->names = (wchar_t *)(s->processes + count);
    DWORD name_start = 0;
    int n = 0;
    for (DWORD i = 0; i < slot_count; i++) {
        const DecodedSlot *d = &slots[i];
        if (!d->alive)
            continue;
        int name_len = d->name_len ? MultiByteToWideChar(CP_UTF8, 0, (const char *)d->name, d->name_len,
                                                         s->names + name_start, d->name_len) : 0;
        s->processes[n++] = (ProcessUsage){d->created, d->pid, d->memory_kb, name_start, (unsigned short)name_len, d->cpu};
        name_start += (DWORD)name_len;
    }
    return s;
}
