#include "app.h"
#include <dwmapi.h>
#include <uxtheme.h>
#include <psapi.h>
#include <commdlg.h>
#include <shellapi.h>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

// No C runtime is linked (it would cost a DLL load and startup time); the compiler still emits
// calls to these for struct copies and zeroing.
void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = dst;
    while (n--)
        *d++ = (unsigned char)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    while (n--)
        *d++ = *s++;
    return dst;
}

typedef struct {
    COLORREF bg, panel, fg, dim, sel, border;
    COLORREF cpu, memory, error;
    COLORREF heat[3];  // graph colour at 0%, 50% and 80% and up, blended in between
} Theme;

static const Theme dark_theme = {
    RGB(30, 30, 30), RGB(37, 37, 38), RGB(212, 212, 212), RGB(140, 140, 140), RGB(9, 71, 113), RGB(69, 69, 69),
    RGB(86, 156, 214), RGB(197, 134, 192), RGB(241, 76, 76),
    {RGB(60, 150, 80), RGB(215, 180, 50), RGB(230, 60, 50)},
};

static const Theme light_theme = {
    RGB(255, 255, 255), RGB(243, 243, 243), RGB(30, 30, 30), RGB(110, 110, 110), RGB(204, 228, 247), RGB(200, 200, 200),
    RGB(0, 103, 192), RGB(142, 36, 170), RGB(198, 40, 40),
    {RGB(90, 180, 100), RGB(240, 190, 40), RGB(215, 45, 35)},
};

// Layout sizes at 96 DPI.
enum { PAD = 8, BAR_H = 40, TABS_W = 200, BUTTON_W = 100, HOT_W = 220, METER_H = 28, STATUS_H = 24 };
enum { METER_LABEL_W = 70, METER_TEXT_W = 190 };         // a meter is: label, bar, numbers
enum { GRAPH_H = 70, GRAPH_GAP = 6, AXIS_H = 22, AXIS_TEXT_W = 150 };  // Analyze: CPU graph, memory graph, times
enum { PID_W = 80, CPU_W = 80, MEMORY_W = 110 };         // list columns; the name takes the rest
enum { TAB_RECORD, TAB_ANALYZE };
enum { SORT_NAME, SORT_PID, SORT_CPU, SORT_MEMORY };
enum { HOT = 8000, HOT_MERGE = 10 };  // a hot spot: 80% and up, with dips of up to 10 samples counted in
enum { REC_IDLE, REC_CHOOSING, REC_RUNNING, REC_SAVING };  // choosing: the Save dialog is open

#define SCROLL_END 0x3FFFFFFF
#define GAP_TICKS (5 * 10000000ull)  // samples further apart than 5 s: the PC slept

// One pixel column of the graphs: the highest value of the samples it covers, so no spike is hidden.
typedef struct {
    unsigned short value[2];  // CPU, memory; of 10000
    unsigned char gap;        // the PC slept before one of the samples
    unsigned short line[2];   // the selected process, of 10000 = its own peak; PROCESS_ABSENT for no line
} GraphColumn;

static struct {
    HWND main, list, graph;
    RECT tabs;             // top bar: [Record | Analyze]
    RECT button;           // right of the tabs. Record tab: Record / Stop; Analyze tab: Open
    RECT hot_buttons;      // Analyze tab, right of the button: [previous | next hot spot]
    RECT meters;           // overall CPU above overall memory
    UINT dpi;
    const Theme *theme;
    HFONT ui_font, bold_font;
    int text_h, row_h;
    int tab;
    Sample *live;          // the latest sample; NULL until the first arrives
    int sort;              // SORT_*
    int top, wheel_rest;   // first process shown in the list
    int rec_state;
    ULONGLONG rec_started; // GetTickCount64
    wchar_t rec_path[MAX_PATH];
    wchar_t rec_message[MAX_PATH + 300];  // how the last recording ended; empty for none
    int rec_failed;        // rec_message is an error
    Recording recording;   // sample_count is 0 while none is open
    wchar_t open_path[MAX_PATH];
    wchar_t open_error[300];  // why the last file could not be opened; empty when it could
    DWORD position;        // the sample the slider is on
    Sample *moment;        // that sample with its processes; NULL when it is damaged
    LONGLONG hot_previous, hot_next;  // samples of the hot spots around `position`; -1 for none
    ProcessPoint *points;  // the selected process at every sample; NULL for no selection
    DWORD selected_pid;
    ULONGLONG selected_created;
    wchar_t selected_name[64];
    DWORD peak[2];         // its highest CPU and memory_kb
    GraphColumn *columns;
    int column_count;
    DWORD private_kb;      // this app's memory, read once per sample
    int perf;
    int exit_code;
    DWORD startup_ms;      // 0 until the first paint
} app;

void fatal(const wchar_t *what)
{
    wchar_t msg[256];
    wsprintfW(msg, L"%s failed.", what);
    MessageBoxW(NULL, msg, L"SysHistoryViewer", MB_ICONERROR);
    ExitProcess(1);
}

static int scale(int v)
{
    return MulDiv(v, (int)app.dpi, 96);
}

static void fill(HDC dc, const RECT *r, COLORREF color)
{
    SetBkColor(dc, color);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, r, NULL, 0, NULL);
}

// Starts painting into an off-screen buffer of the part that needs it, so that dragging doesn't flicker.
static HDC paint_begin(HWND hwnd, PAINTSTRUCT *ps, HPAINTBUFFER *buffer)
{
    HDC dc = BeginPaint(hwnd, ps);
    *buffer = BeginBufferedPaint(dc, &ps->rcPaint, BPBF_COMPATIBLEBITMAP, NULL, &dc);
    SetBkMode(dc, TRANSPARENT);
    return dc;
}

static void paint_end(HWND hwnd, PAINTSTRUCT *ps, HPAINTBUFFER buffer)
{
    if (buffer)  // NULL when there was nothing to paint
        EndBufferedPaint(buffer, TRUE);
    EndPaint(hwnd, ps);
}

static DWORD ms_since_process_start(void)
{
    FILETIME created, exited, kernel, user, now;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    GetSystemTimePreciseAsFileTime(&now);
    ULONGLONG start = ((ULONGLONG)created.dwHighDateTime << 32) | created.dwLowDateTime;
    ULONGLONG end = ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime;
    return (DWORD)((end - start) / 10000);
}

static void apply_theme(void)
{
    DWORD light = 1, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &light, &size);
    BOOL dark = light == 0;
    app.theme = dark ? &dark_theme : &light_theme;
    DwmSetWindowAttribute(app.main, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    SetWindowTheme(app.list, dark ? L"DarkMode_Explorer" : L"Explorer", NULL);
}

static void make_fonts(void)
{
    if (app.ui_font)
        DeleteObject(app.ui_font);
    if (app.bold_font)
        DeleteObject(app.bold_font);
    int height = -MulDiv(9, (int)app.dpi, 72);
    app.ui_font = CreateFontW(height, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    app.bold_font = CreateFontW(height, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HDC dc = GetDC(app.main);
    TEXTMETRICW tm;
    HGDIOBJ old = SelectObject(dc, app.ui_font);
    GetTextMetricsW(dc, &tm);
    app.text_h = tm.tmHeight;
    app.row_h = app.text_h + scale(6);
    SelectObject(dc, old);
    ReleaseDC(app.main, dc);
}

static void layout(void)
{
    RECT c;
    GetClientRect(app.main, &c);
    int bar = scale(BAR_H), pad = scale(PAD);
    app.tabs = (RECT){pad, pad, pad + scale(TABS_W), bar - pad};
    app.button = (RECT){app.tabs.right + 2 * pad, pad, app.tabs.right + 2 * pad + scale(BUTTON_W), bar - pad};
    app.hot_buttons = (RECT){app.button.right + pad, pad, app.button.right + pad + scale(HOT_W), bar - pad};
    int graph_h = app.tab == TAB_ANALYZE ? 2 * scale(GRAPH_H) + scale(GRAPH_GAP) + scale(AXIS_H) : 0;
    MoveWindow(app.graph, 0, bar, c.right, graph_h, TRUE);
    app.meters = (RECT){0, bar + graph_h, c.right, bar + graph_h + 2 * scale(METER_H) + pad};
    int list_h = c.bottom - app.meters.bottom - scale(STATUS_H);
    MoveWindow(app.list, 0, app.meters.bottom, c.right, list_h > 0 ? list_h : 0, TRUE);
}

static void perf_print(const char *text)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE), console = NULL;
    if (!out || out == INVALID_HANDLE_VALUE) {
        if (!AttachConsole(ATTACH_PARENT_PROCESS))
            return;
        out = console = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    }
    DWORD written;
    WriteFile(out, text, (DWORD)lstrlenA(text), &written, NULL);
    if (console)
        CloseHandle(console);
}

// PROCESS_MEMORY_COUNTERS_EX2, missing from the mingw headers. PrivateWorkingSetSize is the number
// Task Manager shows; the peak working set is mostly shared system DLL pages.
typedef struct {
    DWORD cb, PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
        QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivateUsage,
        PrivateWorkingSetSize;
    ULONG64 SharedCommitUsage;
} MemoryCounters;

static MemoryCounters memory_counters(void)
{
    MemoryCounters mem = {sizeof mem};
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&mem, sizeof mem);
    return mem;
}

// What the meters and the list show; NULL for nothing.
static Sample *shown_sample_or_null(void)
{
    return app.tab == TAB_RECORD ? app.live : app.moment;
}

// ---- process list ----------------------------------------------------------------------------

// CPU and memory: highest first; name and PID: ascending. Ties are broken so that rows don't jump about.
static int comes_before(const Sample *s, const ProcessUsage *a, const ProcessUsage *b)
{
    if (app.sort == SORT_NAME) {
        int order = CompareStringOrdinal(s->names + a->name_start, a->name_len, s->names + b->name_start, b->name_len, TRUE);
        if (order != CSTR_EQUAL)
            return order == CSTR_LESS_THAN;
    }
    if (app.sort == SORT_CPU && a->cpu != b->cpu)
        return a->cpu > b->cpu;
    if ((app.sort == SORT_CPU || app.sort == SORT_MEMORY) && a->memory_kb != b->memory_kb)
        return a->memory_kb > b->memory_kb;
    return a->pid < b->pid;
}

static void sort_processes(Sample *s)
{
    // Shell sort: there is no C runtime to take qsort from, and a few hundred rows take microseconds.
    for (int gap = s->process_count / 2; gap > 0; gap /= 2) {
        for (int i = gap; i < s->process_count; i++) {
            ProcessUsage row = s->processes[i];
            int j = i;
            for (; j >= gap && comes_before(s, &row, &s->processes[j - gap]); j -= gap)
                s->processes[j] = s->processes[j - gap];
            s->processes[j] = row;
        }
    }
}

// Rows that fit below the column header.
static int list_visible_rows(void)
{
    RECT c;
    GetClientRect(app.list, &c);
    int rows = c.bottom / app.row_h - 1;
    return rows > 1 ? rows : 1;
}

static void list_scroll_to(int top)
{
    int count = shown_sample_or_null() ? shown_sample_or_null()->process_count : 0, visible = list_visible_rows();
    if (top > count - visible)
        top = count - visible;
    if (top < 0)
        top = 0;
    SCROLLINFO si = {sizeof si, SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL, 0, count ? count - 1 : 0,
                     (UINT)visible, top, 0};
    SetScrollInfo(app.list, SB_VERT, &si, TRUE);
    app.top = top;
    InvalidateRect(app.list, NULL, FALSE);
}

// One row of the list, or its header: name on the left, three right-aligned columns.
static void paint_row(HDC dc, int width, int y, const wchar_t *name, int name_len, const wchar_t *pid,
                      const wchar_t *cpu, const wchar_t *memory)
{
    int pad = scale(PAD), text_y = y + (app.row_h - app.text_h) / 2;
    int right = width - pad;
    const wchar_t *columns[] = {memory, cpu, pid};
    int widths[] = {MEMORY_W, CPU_W, PID_W};
    for (int i = 0; i < 3; i++) {
        RECT r = {right - scale(widths[i]), text_y, right, y + app.row_h};
        DrawTextW(dc, columns[i], -1, &r, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX);
        right = r.left;
    }
    RECT r = {pad, text_y, right, y + app.row_h};
    DrawTextW(dc, name, name_len, &r, DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
}

// Which column of the list the mouse is over; the widths are those of paint_row.
static int column_at(int x)
{
    RECT c;
    GetClientRect(app.list, &c);
    int from_right = c.right - scale(PAD) - x;
    if (from_right < scale(MEMORY_W))
        return SORT_MEMORY;
    if (from_right < scale(MEMORY_W) + scale(CPU_W))
        return SORT_CPU;
    return from_right < scale(MEMORY_W) + scale(CPU_W) + scale(PID_W) ? SORT_PID : SORT_NAME;
}

static void go_to(LONGLONG position);
static void select_process(const Sample *s, const ProcessUsage *p);

static void list_paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HPAINTBUFFER buffer;
    HDC dc = paint_begin(hwnd, &ps, &buffer);
    RECT c;
    GetClientRect(hwnd, &c);
    const Theme *t = app.theme;
    const Sample *s = shown_sample_or_null();
    HGDIOBJ old = SelectObject(dc, app.bold_font);

    RECT header = {0, 0, c.right, app.row_h};
    fill(dc, &header, t->bg);
    SetTextColor(dc, t->dim);
    paint_row(dc, c.right, 0, app.sort == SORT_NAME ? L"Process \x25B4" : L"Process", -1,
              app.sort == SORT_PID ? L"PID \x25B4" : L"PID", app.sort == SORT_CPU ? L"CPU \x25BE" : L"CPU",
              app.sort == SORT_MEMORY ? L"Memory \x25BE" : L"Memory");

    SelectObject(dc, app.ui_font);
    SetTextColor(dc, t->fg);
    int y = app.row_h;
    for (int i = app.top; s && i < s->process_count && y < c.bottom; i++, y += app.row_h) {
        const ProcessUsage *p = &s->processes[i];
        RECT r = {0, y, c.right, y + app.row_h};
        int selected = app.tab == TAB_ANALYZE && app.points && p->pid == app.selected_pid && p->created == app.selected_created;
        fill(dc, &r, selected ? t->sel : t->panel);
        wchar_t pid[16], cpu[16], memory[32];
        wsprintfW(pid, L"%lu", p->pid);
        wsprintfW(cpu, L"%d.%d%%", p->cpu / 100, p->cpu / 10 % 10);
        wsprintfW(memory, L"%lu.%lu MB", p->memory_kb / 1024, p->memory_kb % 1024 * 10 / 1024);
        paint_row(dc, c.right, y, s->names + p->name_start, p->name_len, pid, cpu, memory);
    }
    RECT rest = {0, y, c.right, c.bottom};
    fill(dc, &rest, t->panel);
    SelectObject(dc, old);
    paint_end(hwnd, &ps, buffer);
}

static LRESULT CALLBACK list_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT:
        list_paint(hwnd);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        if (app.list)  // WM_SIZE also arrives inside CreateWindow, before the handle is stored
            list_scroll_to(app.top);
        return 0;
    case WM_LBUTTONDOWN: {
        SetFocus(hwnd);
        Sample *s = shown_sample_or_null();
        int row = app.top + (short)HIWORD(lp) / app.row_h - 1;
        if (!s)
            return 0;
        if ((short)HIWORD(lp) < app.row_h) {
            app.sort = column_at((short)LOWORD(lp));
            sort_processes(s);
            list_scroll_to(0);
        } else if (app.tab == TAB_ANALYZE && row < s->process_count) {
            select_process(s, &s->processes[row]);
        }
        return 0;
    }
    case WM_VSCROLL: {
        SCROLLINFO si = {sizeof si, SIF_TRACKPOS};
        switch (LOWORD(wp)) {
        case SB_LINEUP: list_scroll_to(app.top - 1); break;
        case SB_LINEDOWN: list_scroll_to(app.top + 1); break;
        case SB_PAGEUP: list_scroll_to(app.top - list_visible_rows()); break;
        case SB_PAGEDOWN: list_scroll_to(app.top + list_visible_rows()); break;
        case SB_TOP: list_scroll_to(0); break;
        case SB_BOTTOM: list_scroll_to(SCROLL_END); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION:
            GetScrollInfo(hwnd, SB_VERT, &si);
            list_scroll_to(si.nTrackPos);
            break;
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        // 3 rows per 120-unit notch; the remainder is kept for smooth touchpads.
        app.wheel_rest += GET_WHEEL_DELTA_WPARAM(wp);
        int rows = app.wheel_rest / 40;
        app.wheel_rest -= rows * 40;
        list_scroll_to(app.top - rows);
        return 0;
    }
    case WM_KEYDOWN:
        switch (wp) {
        case VK_UP: list_scroll_to(app.top - 1); break;
        case VK_DOWN: list_scroll_to(app.top + 1); break;
        case VK_PRIOR: list_scroll_to(app.top - list_visible_rows()); break;
        case VK_NEXT: list_scroll_to(app.top + list_visible_rows()); break;
        case VK_HOME: list_scroll_to(0); break;
        case VK_END: list_scroll_to(SCROLL_END); break;
        case VK_LEFT: go_to((LONGLONG)app.position - 1); break;
        case VK_RIGHT: go_to((LONGLONG)app.position + 1); break;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- graph slider, Analyze tab ---------------------------------------------------------------

// The graphs start under the meters' bars and end at the window's right padding.
static int graph_left(void)
{
    return scale(PAD) + scale(METER_LABEL_W);
}

static int summary_value(const SampleSummary *s, int memory)
{
    return memory ? (int)(s->memory_used_kb * (ULONGLONG)10000 / app.recording.memory_total_kb) : (int)s->cpu;
}

// Samples [first, end) that pixel column `x` covers; one sample can cover several columns.
static void column_samples(int x, DWORD *first, DWORD *end)
{
    ULONGLONG n = app.recording.sample_count, w = (ULONGLONG)app.column_count;
    *first = (DWORD)(x * n / w);
    *end = (DWORD)((x + 1) * n / w);
    if (*end <= *first)
        *end = *first + 1;
}

// Works out the columns again after a new recording or width.
static void graph_measure(void)
{
    RECT c;
    GetClientRect(app.graph, &c);
    if (app.columns)
        HeapFree(GetProcessHeap(), 0, app.columns);
    app.columns = NULL;
    app.column_count = c.right - scale(PAD) - graph_left();
    if (app.column_count <= 0 || !app.recording.sample_count) {
        app.column_count = 0;
        return;
    }
    app.columns = heap_alloc((SIZE_T)app.column_count * sizeof *app.columns);
    const SampleSummary *samples = app.recording.samples;
    for (int x = 0; x < app.column_count; x++) {
        GraphColumn column = {.line = {PROCESS_ABSENT, PROCESS_ABSENT}};
        DWORD first, end;
        column_samples(x, &first, &end);
        for (DWORD i = first; i < end; i++) {
            for (int memory = 0; memory < 2; memory++) {
                int value = summary_value(&samples[i], memory);
                if (value > column.value[memory])
                    column.value[memory] = (unsigned short)value;
                if (!app.points || app.points[i].cpu == PROCESS_ABSENT)
                    continue;
                ULONGLONG point = memory ? app.points[i].memory_kb : app.points[i].cpu;
                value = app.peak[memory] ? (int)(point * 10000 / app.peak[memory]) : 0;
                if (column.line[memory] == PROCESS_ABSENT || value > column.line[memory])
                    column.line[memory] = (unsigned short)value;
            }
        }
        // A sample wider than a pixel has the gap on its first column only.
        DWORD before = 0, unused;
        if (x)
            column_samples(x - 1, &before, &unused);
        for (DWORD i = x ? (before == first ? end : first) : 1; i < end; i++)
            column.gap |= samples[i].time > samples[i - 1].time + GAP_TICKS;
        app.columns[x] = column;
    }
}

static COLORREF blend(COLORREF from, COLORREF to, int part, int whole)
{
    return RGB(GetRValue(from) + (GetRValue(to) - GetRValue(from)) * part / whole,
               GetGValue(from) + (GetGValue(to) - GetGValue(from)) * part / whole,
               GetBValue(from) + (GetBValue(to) - GetBValue(from)) * part / whole);
}

static COLORREF heat_color(int value)
{
    const COLORREF *heat = app.theme->heat;
    if (value >= HOT)
        return heat[2];
    return value < 5000 ? blend(heat[0], heat[1], value, 5000) : blend(heat[1], heat[2], value - 5000, HOT - 5000);
}

// Local time; with_date: "2026-12-22 18:50:17", otherwise "18:50:17".
static void format_time(ULONGLONG time, int with_date, wchar_t *out)
{
    FILETIME ft = {(DWORD)time, (DWORD)(time >> 32)};
    SYSTEMTIME utc = {0}, t = {0};
    FileTimeToSystemTime(&ft, &utc);
    SystemTimeToTzSpecificLocalTime(NULL, &utc, &t);
    if (with_date)
        out += wsprintfW(out, L"%04d-%02d-%02d ", t.wYear, t.wMonth, t.wDay);
    wsprintfW(out, L"%02d:%02d:%02d", t.wHour, t.wMinute, t.wSecond);
}

static void graph_paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HPAINTBUFFER buffer;
    HDC dc = paint_begin(hwnd, &ps, &buffer);
    RECT c;
    GetClientRect(hwnd, &c);
    const Theme *t = app.theme;
    fill(dc, &c, t->bg);
    HGDIOBJ old = SelectObject(dc, app.ui_font);
    int left = graph_left(), right = left + app.column_count, graph_h = scale(GRAPH_H);

    const wchar_t *labels[] = {L"CPU", L"Memory"};
    for (int memory = 0; memory < 2 && app.columns; memory++) {
        int top = memory * (graph_h + scale(GRAPH_GAP));
        wchar_t text[64];
        lstrcpyW(text, labels[memory]);
        if (app.points && memory)
            wsprintfW(text, L"Memory\npeak\n%lu.%lu MB", app.peak[1] / 1024, app.peak[1] % 1024 * 10 / 1024);
        else if (app.points)
            wsprintfW(text, L"CPU\npeak\n%lu.%lu%%", app.peak[0] / 100, app.peak[0] / 10 % 10);
        RECT label = {scale(PAD), top + (graph_h - (app.points ? 3 : 1) * app.text_h) / 2, left, top + graph_h};
        SetTextColor(dc, t->dim);
        DrawTextW(dc, text, -1, &label, 0);
        RECT area = {left, top, right, top + graph_h};
        fill(dc, &area, t->panel);
        for (int x = 0; x < app.column_count; x++) {
            int value = app.columns[x].value[memory];
            RECT bar = {left + x, top + graph_h - MulDiv(graph_h, value, 10000), left + x + 1, top + graph_h};
            if (bar.top == bar.bottom)
                bar.top--;  // 0% still shows that there is a sample
            fill(dc, &bar, heat_color(value));
            if (app.columns[x].gap) {
                RECT gap = {left + x, top, left + x + scale(2), top + graph_h};
                fill(dc, &gap, t->dim);
            }
        }
        // The selected process: a step line, joined from column to column while it runs.
        int thick = scale(2), previous = -1;
        for (int x = 0; x < app.column_count; x++) {
            int value = app.columns[x].line[memory];
            if (value == PROCESS_ABSENT) {
                previous = -1;
                continue;
            }
            int y = top + (graph_h - thick) - MulDiv(graph_h - thick, value, 10000);
            if (previous < 0)
                previous = y;
            RECT line = {left + x, y < previous ? y : previous, left + x + 1, (y > previous ? y : previous) + thick};
            fill(dc, &line, t->fg);
            previous = y;
        }
    }

    if (app.columns) {
        const Recording *r = &app.recording;
        int bottom = 2 * graph_h + scale(GRAPH_GAP);
        int x = left + (int)((2 * (ULONGLONG)app.position + 1) * (ULONGLONG)app.column_count / (2 * (ULONGLONG)r->sample_count));
        RECT marker = {x - scale(1), 0, x + scale(1), bottom + scale(3)};
        fill(dc, &marker, t->fg);

        // The selected time follows the marker; the start and end times give way to it.
        int half = scale(AXIS_TEXT_W) / 2, middle = x;
        if (middle > right - half)
            middle = right - half;
        if (middle < left + half)
            middle = left + half;
        RECT axis = {left, bottom, right, c.bottom};
        wchar_t text[64];
        SetTextColor(dc, t->dim);
        if (middle - half > left + half) {
            format_time(r->samples[0].time, 0, text);
            DrawTextW(dc, text, -1, &axis, DT_LEFT | DT_BOTTOM | DT_SINGLELINE);
        }
        if (middle + half < right - half) {
            format_time(r->samples[r->sample_count - 1].time, 0, text);
            DrawTextW(dc, text, -1, &axis, DT_RIGHT | DT_BOTTOM | DT_SINGLELINE);
        }
        axis.left = middle - half;
        axis.right = middle + half;
        SetTextColor(dc, t->fg);
        SelectObject(dc, app.bold_font);
        format_time(r->samples[app.position].time, 1, text);
        DrawTextW(dc, text, -1, &axis, DT_CENTER | DT_BOTTOM | DT_SINGLELINE | DT_NOCLIP);
    }
    SelectObject(dc, old);
    paint_end(hwnd, &ps, buffer);
}

// Finds the hot spots on both sides of the slider. A hot spot is a stretch of one graph at HOT and up, and is
// where that stretch peaks. CPU and memory count separately: memory that stays high would hide the CPU's.
static void find_hot_spots(void)
{
    const Recording *r = &app.recording;
    app.hot_previous = app.hot_next = -1;
    for (int memory = 0; memory < 2; memory++) {
        for (DWORD i = 0; i < r->sample_count; i++) {
            int highest = summary_value(&r->samples[i], memory);
            if (highest < HOT)
                continue;
            DWORD peak = i, last_hot = i;
            for (DWORD j = i + 1; j < r->sample_count && j - last_hot <= HOT_MERGE; j++) {
                int value = summary_value(&r->samples[j], memory);
                if (value >= HOT)
                    last_hot = j;
                if (value > highest) {
                    highest = value;
                    peak = j;
                }
            }
            if (peak < app.position && (LONGLONG)peak > app.hot_previous)
                app.hot_previous = peak;
            if (peak > app.position && (app.hot_next < 0 || peak < app.hot_next))
                app.hot_next = peak;
            i = last_hot;
        }
    }
}

// Draws a process of the shown moment over the graphs; the selected one again for none.
static void select_process(const Sample *s, const ProcessUsage *p)
{
    int same = app.points && p->pid == app.selected_pid && p->created == app.selected_created;
    if (app.points)
        HeapFree(GetProcessHeap(), 0, app.points);
    app.points = NULL;
    if (!same) {
        SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_WAIT));  // reads the whole recording
        app.selected_pid = p->pid;
        app.selected_created = p->created;
        lstrcpynW(app.selected_name, s->names + p->name_start, p->name_len < 63 ? p->name_len + 1 : 64);
        app.points = heap_alloc((SIZE_T)app.recording.sample_count * sizeof *app.points);
        history_read_process(&app.recording, p->pid, p->created, app.points);
        app.peak[0] = app.peak[1] = 0;
        for (DWORD i = 0; i < app.recording.sample_count; i++) {
            const ProcessPoint *point = &app.points[i];
            if (point->cpu == PROCESS_ABSENT)
                continue;
            if (point->cpu > app.peak[0])
                app.peak[0] = point->cpu;
            if (point->memory_kb > app.peak[1])
                app.peak[1] = point->memory_kb;
        }
    }
    graph_measure();
    InvalidateRect(app.graph, NULL, FALSE);
    InvalidateRect(app.list, NULL, FALSE);
    InvalidateRect(app.main, NULL, FALSE);
}

// Moves the slider to a sample and shows it.
static void go_to(LONGLONG position)
{
    if (app.tab != TAB_ANALYZE || !app.recording.sample_count)
        return;
    if (position < 0)
        position = 0;
    if (position >= app.recording.sample_count)
        position = app.recording.sample_count - 1;
    if (app.moment && app.position == (DWORD)position)
        return;
    app.position = (DWORD)position;
    if (app.moment)
        HeapFree(GetProcessHeap(), 0, app.moment);
    app.moment = history_read_or_null(&app.recording, app.position);
    if (app.moment)
        sort_processes(app.moment);
    find_hot_spots();
    list_scroll_to(app.top);
    InvalidateRect(app.graph, NULL, FALSE);
    InvalidateRect(app.main, NULL, FALSE);
}

// The mouse is at (x, y) with the button down. Of the samples under that pixel it picks the highest of the
// graph the mouse is over, which is the one the pixel shows.
static void graph_drag(int x, int y)
{
    if (!app.column_count)
        return;
    x -= graph_left();
    if (x < 0)
        x = 0;
    if (x >= app.column_count)
        x = app.column_count - 1;
    int memory = y >= scale(GRAPH_H) + scale(GRAPH_GAP) / 2;
    DWORD first, end;
    column_samples(x, &first, &end);
    DWORD best = first;
    for (DWORD i = first + 1; i < end; i++) {
        if (summary_value(&app.recording.samples[i], memory) > summary_value(&app.recording.samples[best], memory))
            best = i;
    }
    go_to(best);
}

static LRESULT CALLBACK graph_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT:
        graph_paint(hwnd);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        if (app.graph) {  // see list_proc
            graph_measure();
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN:
        SetFocus(app.list);  // which has the keys
        SetCapture(hwnd);
        graph_drag((short)LOWORD(lp), (short)HIWORD(lp));
        return 0;
    case WM_MOUSEMOVE:
        if (GetCapture() == hwnd)
            graph_drag((short)LOWORD(lp), (short)HIWORD(lp));
        return 0;
    case WM_LBUTTONUP:
        ReleaseCapture();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- recording -------------------------------------------------------------------------------

// What Windows says about an error; `out` has room for 256 characters.
static void error_text(DWORD error, wchar_t *out)
{
    out[0] = 0;
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK, NULL,
                   error, 0, out, 256, NULL);
}

static void record_failed(DWORD error)
{
    wchar_t reason[256];
    error_text(error, reason);
    wsprintfW(app.rec_message, L"Recording stopped: %s", reason);
    app.rec_failed = 1;
}

// Asks which file to open or where to save, starting in Documents\SysHistory, or Documents when there is no such
// folder; returns 0 when cancelled. It doesn't create the folder: Documents is often synced by OneDrive, and one
// folder created and removed there was measured to keep Explorer at 8 busy cores for most of a minute.
// `path` has room for MAX_PATH characters. Saving suggests <date>_<time>.syshist.
static int choose_file(wchar_t *path, int saving)
{
    // Loaded on the first use: linking it would load the shell DLLs at every start.
    typedef BOOL(WINAPI * GetFileName)(OPENFILENAMEW *);
    HMODULE comdlg = LoadLibraryExW(L"comdlg32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    GetFileName get_file_name =
        comdlg ? (GetFileName)(void *)GetProcAddress(comdlg, saving ? "GetSaveFileNameW" : "GetOpenFileNameW") : NULL;
    if (!get_file_name)
        fatal(L"Loading comdlg32.dll");

    wchar_t folder[MAX_PATH] = L"";
    DWORD size = (MAX_PATH - 50) * sizeof(wchar_t);  // leaves room for what is added below
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders",
                     L"Personal", RRF_RT_REG_SZ, NULL, folder, &size) == 0) {
        int documents_len = lstrlenW(folder);
        lstrcatW(folder, L"\\SysHistory");
        if (GetFileAttributesW(folder) == INVALID_FILE_ATTRIBUTES)
            folder[documents_len] = 0;
    }
    path[0] = 0;
    if (saving) {
        SYSTEMTIME now;
        GetLocalTime(&now);
        wsprintfW(path, L"%04d-%02d-%02d_%02d-%02d-%02d.syshist", now.wYear, now.wMonth, now.wDay, now.wHour,
                  now.wMinute, now.wSecond);
    }
    OPENFILENAMEW ofn = {sizeof ofn};
    ofn.hwndOwner = app.main;
    ofn.lpstrFilter = L"System history (*.syshist)\0*.syshist\0";
    ofn.lpstrFile = path;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrInitialDir = folder[0] ? folder : NULL;
    ofn.lpstrTitle = saving ? L"Record to" : L"Open recording";
    ofn.lpstrDefExt = L"syshist";
    ofn.Flags = (saving ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST) | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    return get_file_name(&ofn);
}

static void record_clicked(void)
{
    if (app.rec_state == REC_RUNNING) {
        history_stop();
        app.rec_state = REC_SAVING;
    } else if (app.rec_state == REC_IDLE) {
        app.rec_state = REC_CHOOSING;
        int chosen = choose_file(app.rec_path, 1);
        app.rec_state = REC_IDLE;
        if (!chosen)
            return;
        app.rec_message[0] = 0;
        app.rec_failed = 0;
        DWORD error = history_start(app.rec_path, app.main);
        if (error) {
            record_failed(error);
        } else {
            app.rec_state = REC_RUNNING;
            app.rec_started = GetTickCount64();
        }
    }
    InvalidateRect(app.main, NULL, FALSE);
}

static void on_saved(DWORD error)
{
    if (app.rec_state != REC_RUNNING && app.rec_state != REC_SAVING)
        return;  // record_finish already waited for the thread and closed it
    history_wait(INFINITE);  // the thread has nothing left to do
    app.rec_state = REC_IDLE;
    if (error)
        record_failed(error);
    else
        wsprintfW(app.rec_message, L"Saved %s", app.rec_path);
    InvalidateRect(app.main, NULL, FALSE);
}

// The app or Windows is closing: finish the file first. A disk that takes longer costs the last minute.
static void record_finish(void)
{
    if (app.rec_state == REC_RUNNING)
        history_stop();
    if (app.rec_state == REC_RUNNING || app.rec_state == REC_SAVING)
        history_wait(4000);  // Windows ends an app that takes over 5 s to shut down
    app.rec_state = REC_IDLE;
}

// ---- main window -----------------------------------------------------------------------------

static void select_tab(int tab)
{
    app.tab = tab;
    int show = tab == TAB_RECORD || app.recording.sample_count ? SW_SHOW : SW_HIDE;
    ShowWindow(app.list, show);
    ShowWindow(app.graph, tab == TAB_ANALYZE ? show : SW_HIDE);
    layout();
    if (shown_sample_or_null())
        sort_processes(shown_sample_or_null());  // the order may have been changed on the other tab
    list_scroll_to(0);
    SetFocus(app.list);
    InvalidateRect(app.main, NULL, FALSE);
}

// Opens a recording in the Analyze tab. A file that can't be opened leaves the one that is.
static void open_recording(const wchar_t *path)
{
    Recording opened;
    DWORD error = history_open(path, &opened);
    app.open_error[0] = 0;
    if (error == ERROR_INVALID_DATA) {
        lstrcpyW(app.open_error, L"Not a recording, or it has no complete minute in it.");
    } else if (error) {
        error_text(error, app.open_error);
    } else {
        if (app.recording.sample_count)
            history_close(&app.recording);
        if (app.moment)
            HeapFree(GetProcessHeap(), 0, app.moment);
        app.moment = NULL;
        if (app.points)
            HeapFree(GetProcessHeap(), 0, app.points);
        app.points = NULL;
        app.recording = opened;
        lstrcpynW(app.open_path, path, MAX_PATH);
    }
    select_tab(TAB_ANALYZE);
    if (!error) {
        graph_measure();
        go_to(0);
    }
}

static void on_drop(HDROP drop)
{
    // Loaded on the first drop: linking shell32 would load it at every start.
    typedef UINT(WINAPI * DragQueryFileFn)(HDROP, UINT, wchar_t *, UINT);
    typedef void(WINAPI * DragFinishFn)(HDROP);
    HMODULE shell = LoadLibraryExW(L"shell32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!shell)
        fatal(L"Loading shell32.dll");
    wchar_t path[MAX_PATH];
    UINT len = ((DragQueryFileFn)(void *)GetProcAddress(shell, "DragQueryFileW"))(drop, 0, path, MAX_PATH);
    ((DragFinishFn)(void *)GetProcAddress(shell, "DragFinish"))(drop);
    if (len)
        open_recording(path);
}

// Label, bar filled to `value` of `full`, and the numbers.
static void paint_meter(HDC dc, int y, const wchar_t *label, int value, int full, COLORREF color, const wchar_t *text)
{
    const Theme *t = app.theme;
    int pad = scale(PAD), height = scale(METER_H);
    RECT r = {pad, y, pad + scale(METER_LABEL_W), y + height};
    SetTextColor(dc, t->dim);
    DrawTextW(dc, label, -1, &r, DT_VCENTER | DT_SINGLELINE);
    r = (RECT){app.meters.right - pad - scale(METER_TEXT_W), y, app.meters.right - pad, y + height};
    SetTextColor(dc, t->fg);
    DrawTextW(dc, text, -1, &r, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    RECT track = {pad + scale(METER_LABEL_W), y + scale(8), r.left, y + height - scale(8)};
    if (track.right <= track.left)
        return;
    RECT used = track;
    used.right = used.left + MulDiv(track.right - track.left, value, full);
    track.left = used.right;
    fill(dc, &used, color);
    fill(dc, &track, t->border);
}

static void main_paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HPAINTBUFFER buffer;
    HDC dc = paint_begin(hwnd, &ps, &buffer);
    RECT c;
    GetClientRect(hwnd, &c);
    const Theme *t = app.theme;
    const Sample *s = shown_sample_or_null();
    HGDIOBJ old = SelectObject(dc, app.ui_font);

    RECT status = {0, c.bottom - scale(STATUS_H), c.right, c.bottom};
    RECT body = {0, 0, c.right, s ? app.meters.bottom : status.top};
    fill(dc, &body, t->bg);

    int middle = (app.tabs.left + app.tabs.right) / 2;
    const wchar_t *names[] = {app.rec_state == REC_RUNNING ? L"\x25CF Record" : L"Record", L"Analyze"};
    for (int i = 0; i < 2; i++) {
        RECT r = {i ? middle : app.tabs.left, app.tabs.top, i ? app.tabs.right : middle, app.tabs.bottom};
        fill(dc, &r, i == app.tab ? t->sel : t->panel);
        SetTextColor(dc, i == app.tab ? t->fg : t->dim);
        DrawTextW(dc, names[i], -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    // The button, and next to it what is being recorded or shown.
    const wchar_t *button = L"Open\x2026", *message = app.open_error[0] ? app.open_error : app.open_path;
    COLORREF button_color = t->fg;
    int is_error = app.open_error[0] != 0;
    wchar_t progress[128];
    if (app.tab == TAB_RECORD) {
        button = app.rec_state == REC_RUNNING ? L"\x25A0  Stop" : app.rec_state == REC_SAVING ? L"Saving\x2026" : L"\x25CF  Record";
        button_color = app.rec_state == REC_SAVING ? t->dim : t->error;
        message = app.rec_message;
        is_error = app.rec_failed;
        if (app.rec_state == REC_RUNNING) {
            DWORD seconds = (DWORD)((GetTickCount64() - app.rec_started) / 1000);
            wsprintfW(progress, L"%lu:%02lu:%02lu   \x00b7   %lu KB saved, saves every minute", seconds / 3600,
                      seconds / 60 % 60, seconds % 60, (DWORD)(history_bytes_written() / 1024));
            message = progress;
        }
    }
    fill(dc, &app.button, t->panel);
    SetTextColor(dc, button_color);
    DrawTextW(dc, button, -1, &app.button, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    int message_left = app.button.right;
    if (app.tab == TAB_ANALYZE && app.recording.sample_count) {
        message_left = app.hot_buttons.right;
        int split = (app.hot_buttons.left + app.hot_buttons.right) / 2;
        RECT previous = app.hot_buttons, next = app.hot_buttons;
        previous.right = split - 1;
        next.left = split + 1;
        fill(dc, &previous, t->panel);
        SetTextColor(dc, app.hot_previous < 0 ? t->dim : t->fg);
        DrawTextW(dc, L"\x25C0  Hot spot", -1, &previous, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        fill(dc, &next, t->panel);
        SetTextColor(dc, app.hot_next < 0 ? t->dim : t->fg);
        DrawTextW(dc, L"Hot spot  \x25B6", -1, &next, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    RECT message_rect = {message_left + 2 * scale(PAD), app.button.top, c.right - scale(PAD), app.button.bottom};
    SetTextColor(dc, is_error ? t->error : t->fg);
    DrawTextW(dc, message, -1, &message_rect, DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_PATH_ELLIPSIS);

    wchar_t text[256];
    if (app.tab == TAB_ANALYZE && !s) {
        RECT r = {scale(PAD), app.recording.sample_count ? app.meters.top : scale(BAR_H), c.right, status.top};
        SetTextColor(dc, t->dim);
        DrawTextW(dc, app.recording.sample_count ? L"This part of the recording is damaged."
                                                 : L"Open a recording, or drop one here.", -1, &r, DT_SINGLELINE);
    } else if (s) {
        wsprintfW(text, L"%d.%d%%", s->cpu / 100, s->cpu / 10 % 10);
        paint_meter(dc, app.meters.top, L"CPU", s->cpu, CPU_FULL, t->cpu, text);
        int percent = (int)(s->memory_used_kb * 100 / s->memory_total_kb);
        DWORD used = (DWORD)(s->memory_used_kb * 10 / (1024 * 1024)), total = (DWORD)(s->memory_total_kb * 10 / (1024 * 1024));
        wsprintfW(text, L"%lu.%lu / %lu.%lu GB (%d%%)", used / 10, used % 10, total / 10, total % 10, percent);
        paint_meter(dc, app.meters.top + scale(METER_H), L"Memory", percent, 100, t->memory, text);
    }

    fill(dc, &status, t->panel);
    int len = 0;
    if (s)
        len = wsprintfW(text, L"%d processes   \x00b7   ", s->process_count);
    if (s && app.tab == TAB_RECORD)
        len += wsprintfW(text + len, L"sampled in %lu.%lu ms   \x00b7   ", s->elapsed_us / 1000, s->elapsed_us % 1000 / 100);
    if (app.tab == TAB_ANALYZE && app.recording.sample_count)
        len += wsprintfW(text + len, L"sample %lu of %lu   \x00b7   ", app.position + 1, app.recording.sample_count);
    if (app.tab == TAB_ANALYZE && app.points)
        len += wsprintfW(text + len, L"line: %s %lu   \x00b7   ", app.selected_name, app.selected_pid);
    wsprintfW(text + len, L"this app %lu.%lu MB", app.private_kb / 1024, app.private_kb % 1024 * 10 / 1024);
    status.left = scale(PAD);
    SetTextColor(dc, t->dim);
    DrawTextW(dc, text, -1, &status, DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, old);
    paint_end(hwnd, &ps, buffer);

    if (!app.startup_ms)
        app.startup_ms = ms_since_process_start();
}

static void on_sample(Sample *s)
{
    if (app.live)
        HeapFree(GetProcessHeap(), 0, app.live);
    app.live = s;
    sort_processes(s);
    app.private_kb = (DWORD)(memory_counters().PrivateWorkingSetSize / 1024);
    if (app.tab == TAB_RECORD) {
        list_scroll_to(app.top);  // the process count may have changed
        InvalidateRect(app.main, NULL, FALSE);
    }

    if (app.perf) {
        UpdateWindow(app.main);  // painted with the numbers before memory is measured
        UpdateWindow(app.list);
        UpdateWindow(app.graph);
        MemoryCounters mem = memory_counters();
        char line[256] = "error: this Windows doesn't report the private working set\r\n";
        if (!mem.PrivateWorkingSetSize)
            app.exit_code = 2;  // 0 KB would pass every budget
        else
            wsprintfA(line, "private_kb=%lu peak_ws_kb=%lu startup_ms=%lu sample_us=%lu processes=%d\r\n",
                      (DWORD)(mem.PrivateWorkingSetSize / 1024), (DWORD)(mem.PeakWorkingSetSize / 1024), app.startup_ms,
                      s->elapsed_us, s->process_count);
        perf_print(line);
        DestroyWindow(app.main);
    }
}

static LRESULT CALLBACK main_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        app.main = hwnd;
        app.dpi = GetDpiForWindow(hwnd);
        app.private_kb = (DWORD)(memory_counters().PrivateWorkingSetSize / 1024);
        make_fonts();
        app.list = CreateWindowExW(0, L"SysHistoryViewerList", NULL, WS_CHILD | WS_VISIBLE | WS_VSCROLL, 0, 0, 0, 0,
                                   hwnd, NULL, GetModuleHandleW(NULL), NULL);
        app.graph = CreateWindowExW(0, L"SysHistoryViewerGraph", NULL, WS_CHILD, 0, 0, 0, 0, hwnd, NULL,
                                    GetModuleHandleW(NULL), NULL);
        apply_theme();
        return 0;
    case WM_SIZE:
        layout();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_PAINT:
        main_paint(hwnd);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDOWN: {
        POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
        if (PtInRect(&app.tabs, p))
            select_tab(p.x >= (app.tabs.left + app.tabs.right) / 2 ? TAB_ANALYZE : TAB_RECORD);
        else if (PtInRect(&app.button, p) && app.tab == TAB_RECORD)
            record_clicked();
        else if (PtInRect(&app.hot_buttons, p) && app.tab == TAB_ANALYZE && app.recording.sample_count) {
            LONGLONG spot = p.x < (app.hot_buttons.left + app.hot_buttons.right) / 2 ? app.hot_previous : app.hot_next;
            if (spot >= 0)
                go_to(spot);
        } else if (PtInRect(&app.button, p)) {
            wchar_t path[MAX_PATH];
            if (choose_file(path, 0))
                open_recording(path);
        }
        return 0;
    }
    case WM_SETFOCUS:
        SetFocus(app.list);
        return 0;
    case WM_DPICHANGED: {
        app.dpi = LOWORD(wp);
        make_fonts();
        const RECT *r = (const RECT *)lp;
        SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN);
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lp && lstrcmpW((const wchar_t *)lp, L"ImmersiveColorSet") == 0) {
            apply_theme();
            RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
        }
        return 0;
    case WM_APP_SAMPLE:
        on_sample((Sample *)lp);
        return 0;
    case WM_DROPFILES:
        on_drop((HDROP)wp);
        return 0;
    case WM_APP_SAVED:
        on_saved((DWORD)wp);
        return 0;
    case WM_ENDSESSION:
        if (wp)
            record_finish();
        return 0;
    case WM_TIMER:
        perf_print("error: timed out waiting for a sample\r\n");
        app.exit_code = 2;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        record_finish();
        PostQuitMessage(app.exit_code);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Copies the next command-line argument, quotes removed, into `out`; returns 0 when there are none.
static int next_arg(const wchar_t **cursor, wchar_t *out, int cap)
{
    const wchar_t *p = *cursor;
    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p)
        return 0;
    int n = 0, quoted = 0;
    for (; *p; p++) {
        if (*p == '"') {
            quoted = !quoted;
            continue;
        }
        if (!quoted && (*p == ' ' || *p == '\t'))
            break;
        if (n < cap - 1)
            out[n++] = *p;
    }
    out[n] = 0;
    *cursor = p;
    return 1;
}

static int run(void)
{
    // SysHistoryViewer.exe [--perf] [recording]
    const wchar_t *cursor = GetCommandLineW();
    wchar_t arg[MAX_PATH], path[MAX_PATH];
    path[0] = 0;
    next_arg(&cursor, arg, MAX_PATH);
    while (next_arg(&cursor, arg, MAX_PATH)) {
        if (lstrcmpW(arg, L"--perf") == 0)
            app.perf = 1;
        else
            lstrcpyW(path, arg);
    }

    app.sort = SORT_CPU;
    HINSTANCE inst = GetModuleHandleW(NULL);
    HCURSOR arrow = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    WNDCLASSW main_class = {0, main_proc, 0, 0, inst, NULL, arrow, NULL, NULL, L"SysHistoryViewer"};
    WNDCLASSW list_class = {0, list_proc, 0, 0, inst, NULL, arrow, NULL, NULL, L"SysHistoryViewerList"};
    WNDCLASSW graph_class = {0, graph_proc, 0, 0, inst, NULL, arrow, NULL, NULL, L"SysHistoryViewerGraph"};
    if (!RegisterClassW(&main_class) || !RegisterClassW(&list_class) || !RegisterClassW(&graph_class))
        fatal(L"RegisterClass");
    HWND hwnd = CreateWindowExW(WS_EX_ACCEPTFILES, L"SysHistoryViewer", L"SysHistoryViewer", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, NULL, NULL, inst, NULL);
    if (!hwnd)
        fatal(L"CreateWindow");
    sample_start(hwnd);
    if (path[0])
        open_recording(path);
    ShowWindow(hwnd, app.perf ? SW_SHOWNOACTIVATE : SW_SHOWDEFAULT);
    UpdateWindow(hwnd);
    if (app.perf)
        SetTimer(hwnd, 1, 30000, NULL);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        // Focus is normally in the list, so the tab key is caught here.
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB && GetKeyState(VK_CONTROL) < 0) {
            select_tab(app.tab == TAB_RECORD ? TAB_ANALYZE : TAB_RECORD);
            continue;
        }
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}

void entry(void)
{
    ExitProcess((UINT)run());
}
