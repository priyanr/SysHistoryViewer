#pragma once
#include <windows.h>

// CPU is in 0.01% of the whole machine: 10000 = every core busy.
#define CPU_FULL 10000

typedef struct {
    ULONGLONG created;    // FILETIME; with pid it identifies a process, as Windows reuses pids
    DWORD pid;
    DWORD memory_kb;      // private working set
    DWORD name_start;     // index into Sample.names
    unsigned short name_len;
    unsigned short cpu;
} ProcessUsage;

// The whole system at one moment. One heap block that also holds the processes and their names.
typedef struct {
    ULONGLONG time;       // FILETIME, UTC
    ULONGLONG memory_total_kb, memory_used_kb;
    DWORD elapsed_us;     // what taking the sample cost
    int cpu;
    int process_count;
    ProcessUsage *processes;
    wchar_t *names;       // not NUL-terminated
} Sample;

// One sample in a recording without its processes. Stored in the file as it is here.
typedef struct {
    ULONGLONG time;       // FILETIME, UTC; a jump between two samples means the PC slept
    DWORD memory_used_kb;
    DWORD cpu;
} SampleSummary;

// One process at one sample of a recording.
typedef struct {
    DWORD memory_kb;
    unsigned short cpu;   // PROCESS_ABSENT when it wasn't running
} ProcessPoint;
#define PROCESS_ABSENT 0xFFFF

// A .syshist file open for reading. All samples' summaries are in memory, the processes of one block at a time.
typedef struct {
    HANDLE file;
    ULONGLONG memory_total_kb;
    DWORD sample_count;   // at least 1
    SampleSummary *samples;
    ULONGLONG *block_offsets;
    struct DecodedSlot *slots;  // start of the buffer every block is read into; NULL before the first read
    BYTE *raw;            // the unpacked block, at the end of that buffer
    DWORD raw_cap;
    DWORD raw_size;       // 0 while no block is loaded
    DWORD raw_block;      // which block `raw` holds
} Recording;

#define WM_APP_SAMPLE (WM_APP + 1)  // lParam: Sample*, owned by the receiver (HeapFree)
#define WM_APP_SAVED (WM_APP + 2)   // the recording ended and its file is closed; wParam: 0 or the Windows error

__attribute__((noreturn)) void fatal(const wchar_t *what);
void *heap_alloc(SIZE_T size);
void sample_start(HWND notify);

DWORD history_start(const wchar_t *path, HWND notify);  // returns 0 or the Windows error
void history_add(const Sample *s);                      // sampling thread; ignored when not recording
void history_stop(void);                                // WM_APP_SAVED follows
void history_wait(DWORD timeout_ms);                    // for the writer thread to end; once per recording
ULONGLONG history_bytes_written(void);

DWORD history_open(const wchar_t *path, Recording *r);  // returns 0 or the Windows error; ERROR_INVALID_DATA: not a recording
Sample *history_read_or_null(Recording *r, DWORD index);  // one moment, freed with HeapFree; NULL when it is damaged
void history_read_process(Recording *r, DWORD pid, ULONGLONG created, ProcessPoint *points);  // one per sample
void history_close(Recording *r);
