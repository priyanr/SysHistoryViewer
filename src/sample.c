#include "app.h"
#include <winternl.h>

enum { SAMPLE_INTERVAL_MS = 1000, FIRST_INTERVAL_MS = 250 };

// SYSTEM_PROCESS_INFORMATION with the fields winternl.h hides as reserved. NextEntryOffset walks the list.
typedef struct {
    ULONG NextEntryOffset;
    ULONG NumberOfThreads;
    LARGE_INTEGER WorkingSetPrivateSize;
    ULONG HardFaultCount;
    ULONG NumberOfThreadsHighWatermark;
    ULONGLONG CycleTime;
    LARGE_INTEGER CreateTime, UserTime, KernelTime;
    UNICODE_STRING ImageName;
    LONG BasePriority;
    HANDLE UniqueProcessId;
} ProcessEntry;

// CPU time a process had used at the previous sample; CPU % is the difference between two samples.
typedef struct {
    ULONGLONG created, cpu_time;
    DWORD pid;
} CpuTime;

static HWND notify_window;

// Sampling thread only. The buffers are kept between samples and grow when the system does.
static BYTE *query;
static ULONG query_size;
static CpuTime *previous, *current;
static int previous_count, cpu_time_cap;
static ULONGLONG previous_idle, previous_total;

void *heap_alloc(SIZE_T size)
{
    void *p = HeapAlloc(GetProcessHeap(), 0, size);
    if (!p)
        fatal(L"Allocating memory");
    return p;
}

static ULONGLONG filetime_value(FILETIME t)
{
    return ((ULONGLONG)t.dwHighDateTime << 32) | t.dwLowDateTime;
}

static void read_processes(void)
{
    for (;;) {
        ULONG needed = 0;
        NTSTATUS status = NtQuerySystemInformation(SystemProcessInformation, query, query_size, &needed);
        if (status >= 0)
            return;
        if ((ULONG)status != 0xC0000004)  // STATUS_INFO_LENGTH_MISMATCH: the buffer is too small
            fatal(L"Reading the process list");
        if (query)
            VirtualFree(query, 0, MEM_RELEASE);
        query_size = needed + 128 * 1024;  // room for processes and threads that start before the next try
        query = VirtualAlloc(NULL, query_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!query)
            fatal(L"Allocating memory");
    }
}

static const ProcessEntry *next_entry_or_null(const ProcessEntry *e)
{
    return e->NextEntryOffset ? (const ProcessEntry *)((const BYTE *)e + e->NextEntryOffset) : NULL;
}

static Sample *take_sample(void)
{
    LARGE_INTEGER start, end, frequency;
    QueryPerformanceCounter(&start);

    FILETIME now, idle_time, kernel_time, user_time;
    GetSystemTimeAsFileTime(&now);
    GetSystemTimes(&idle_time, &kernel_time, &user_time);
    read_processes();

    // Kernel time includes idle time, so kernel + user is the time of all cores together.
    ULONGLONG idle = filetime_value(idle_time);
    ULONGLONG total = filetime_value(kernel_time) + filetime_value(user_time);
    ULONGLONG total_delta = previous_total ? total - previous_total : 0;
    ULONGLONG idle_delta = idle - previous_idle;
    previous_idle = idle;
    previous_total = total;

    int count = 0;
    DWORD name_chars = 0;
    for (const ProcessEntry *e = (const ProcessEntry *)query; e; e = next_entry_or_null(e)) {
        count++;
        name_chars += e->ImageName.Length / sizeof(wchar_t);
    }
    if (count > cpu_time_cap) {
        int cap = count + 128;
        CpuTime *grown = heap_alloc(cap * sizeof *grown);
        if (previous) {
            CopyMemory(grown, previous, previous_count * sizeof *grown);
            HeapFree(GetProcessHeap(), 0, previous);
            HeapFree(GetProcessHeap(), 0, current);
        }
        previous = grown;
        current = heap_alloc(cap * sizeof *current);
        cpu_time_cap = cap;
    }

    Sample *s = heap_alloc(sizeof *s + count * sizeof(ProcessUsage) + name_chars * sizeof(wchar_t));
    s->processes = (ProcessUsage *)(s + 1);
    s->names = (wchar_t *)(s->processes + count);
    s->time = filetime_value(now);
    s->cpu = total_delta && idle_delta < total_delta ? (int)((total_delta - idle_delta) * CPU_FULL / total_delta) : 0;

    int n = 0, search = 0;
    DWORD name_start = 0;
    for (const ProcessEntry *e = (const ProcessEntry *)query; e; e = next_entry_or_null(e)) {
        DWORD pid = (DWORD)(ULONG_PTR)e->UniqueProcessId;
        if (pid == 0)
            continue;  // the idle process: its CPU time is the time nothing ran
        ULONGLONG created = (ULONGLONG)e->CreateTime.QuadPart;
        ULONGLONG cpu_time = (ULONGLONG)(e->KernelTime.QuadPart + e->UserTime.QuadPart);

        // Windows lists processes in the same order every time, so the search nearly always hits at once.
        // A process that started since the previous sample used all its CPU time in this interval.
        ULONGLONG used = cpu_time;
        for (int i = 0; i < previous_count; i++) {
            const CpuTime *p = &previous[(search + i) % previous_count];
            if (p->pid == pid && p->created == created) {
                used = cpu_time > p->cpu_time ? cpu_time - p->cpu_time : 0;
                search = (search + i + 1) % previous_count;
                break;
            }
        }
        ULONGLONG cpu = total_delta ? used * CPU_FULL / total_delta : 0;
        current[n] = (CpuTime){created, cpu_time, pid};

        unsigned short name_len = e->ImageName.Length / sizeof(wchar_t);
        CopyMemory(s->names + name_start, e->ImageName.Buffer, e->ImageName.Length);
        s->processes[n++] = (ProcessUsage){created, pid, (DWORD)(e->WorkingSetPrivateSize.QuadPart / 1024), name_start,
                                           name_len, (unsigned short)(cpu < CPU_FULL ? cpu : CPU_FULL)};
        name_start += name_len;
    }
    s->process_count = n;
    CpuTime *swap = previous;
    previous = current;
    current = swap;
    previous_count = n;

    MEMORYSTATUSEX memory = {sizeof memory};
    GlobalMemoryStatusEx(&memory);
    s->memory_total_kb = memory.ullTotalPhys / 1024;
    s->memory_used_kb = (memory.ullTotalPhys - memory.ullAvailPhys) / 1024;

    QueryPerformanceCounter(&end);
    QueryPerformanceFrequency(&frequency);
    s->elapsed_us = (DWORD)((end.QuadPart - start.QuadPart) * 1000000 / frequency.QuadPart);
    return s;
}

static DWORD WINAPI sample_thread(void *unused)
{
    (void)unused;
    // CPU % needs two samples: the first is only a baseline, and the second follows quickly.
    HeapFree(GetProcessHeap(), 0, take_sample());
    ULONGLONG next = GetTickCount64() + FIRST_INTERVAL_MS;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now < next)
            Sleep((DWORD)(next - now));
        else
            next = now;  // the PC slept or was overloaded: carry on from here instead of catching up
        Sample *s = take_sample();
        history_add(s);  // before the UI owns the sample and sorts it
        if (!PostMessageW(notify_window, WM_APP_SAMPLE, 0, (LPARAM)s))
            HeapFree(GetProcessHeap(), 0, s);
        next += SAMPLE_INTERVAL_MS;
    }
}

void sample_start(HWND notify)
{
    notify_window = notify;
    HANDLE thread = CreateThread(NULL, 0, sample_thread, NULL, 0, NULL);
    if (!thread)
        fatal(L"CreateThread");
    CloseHandle(thread);
}
