// The part of Windows CE 6 that our code uses, after its public documentation. A function needs a line in functions.txt
// as well: link.py finds it there by its number.
//
// Copyright (c) 2026 ewblom. Licence: GPL-3.0, see the file LICENSE. Sources of others: THIRD_PARTY_NOTICES.md.

#ifndef WINCE_H
#define WINCE_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef signed char i8;
typedef short i16;
typedef int i32;

typedef u16 WCHAR;
typedef const WCHAR *LPCWSTR;
typedef u32 DWORD;
typedef int BOOL;
typedef void *HANDLE;
typedef HANDLE HWND, HMODULE, HINSTANCE;

#define NULL  ((void *)0)
#define TRUE  1
#define FALSE 0

void *memcpy(void *to, const void *from, u32 n);
void *memset(void *to, int value, u32 n);

// ---- files

#define MAX_PATH              260
#define INVALID_HANDLE_VALUE  ((HANDLE) - 1)
#define GENERIC_READ          0x80000000u
#define GENERIC_WRITE         0x40000000u
#define FILE_SHARE_READ       1
#define FILE_SHARE_WRITE      2
#define CREATE_ALWAYS         2
#define OPEN_EXISTING         3
#define FILE_ATTRIBUTE_NORMAL 0x80

typedef struct {
    DWORD dwFileAttributes;
    DWORD times[6];
    DWORD nFileSizeHigh, nFileSizeLow, dwOID;
    WCHAR cFileName[MAX_PATH];
    u8 more[256]; // in case a unit writes more than the documentation says
} FINDDATA;

HANDLE CreateFileW(LPCWSTR name, DWORD access, DWORD share, void *security, DWORD how, DWORD flags, HANDLE like);
BOOL ReadFile(HANDLE f, void *to, DWORD n, DWORD *got, void *overlapped);
BOOL WriteFile(HANDLE f, const void *from, DWORD n, DWORD *written, void *overlapped);
BOOL FlushFileBuffers(HANDLE f);
BOOL CloseHandle(HANDLE h);
BOOL MoveFileW(LPCWSTR from, LPCWSTR to);
BOOL DeleteFileW(LPCWSTR name);
BOOL CreateDirectoryW(LPCWSTR name, void *security);
BOOL RemoveDirectoryW(LPCWSTR name);
DWORD GetFileAttributesW(LPCWSTR name);
HANDLE FindFirstFileW(LPCWSTR pattern, FINDDATA *found);
BOOL FindNextFileW(HANDLE search, FINDDATA *found);
BOOL FindClose(HANDLE search);

// ---- programs, libraries and drivers

#define CE_CURPROC ((HANDLE)66)

typedef struct {
    HANDLE hProcess, hThread;
    DWORD dwProcessId, dwThreadId;
} PROCESS_INFORMATION;

BOOL CreateProcessW(LPCWSTR program, LPCWSTR line, void *security, void *thread_security, BOOL inherit, DWORD flags,
                    void *environment, LPCWSTR folder, void *start, PROCESS_INFORMATION *made);
BOOL TerminateProcess(HANDLE process, DWORD code);
DWORD GetModuleFileNameW(HMODULE module, WCHAR *name, DWORD n);
HMODULE LoadLibraryW(LPCWSTR name);
BOOL FreeLibrary(HMODULE module);
void *GetProcAddressW(HMODULE module, LPCWSTR name);
HANDLE RegisterDevice(LPCWSTR type, DWORD index, LPCWSTR library, DWORD info);
BOOL DeregisterDevice(HANDLE device);
BOOL DeviceIoControl(HANDLE device, DWORD code, void *in, DWORD in_size, void *out, DWORD out_size, DWORD *got,
                     void *overlapped);
DWORD GetLastError(void);
void SetLastError(DWORD error);

// ---- threads and time

#define CE_CURTHREAD ((HANDLE)65)
#define SetEvent(h)  EventModify(h, 3)

typedef struct {
    u32 lo, hi;
} LARGE, ULARGE;

// Windows CE uses 20 bytes of it
typedef struct {
    u32 inside[8];
} CRITICAL_SECTION;

HANDLE CreateThread(void *security, DWORD stack, DWORD (*run)(void *), void *with, DWORD flags, DWORD *id);
HANDLE OpenThread(DWORD access, BOOL inherit, DWORD id);
BOOL CeSetThreadPriority(HANDLE thread, i32 priority);
i32 CeGetThreadPriority(HANDLE thread);
BOOL GetThreadTimes(HANDLE thread, ULARGE *made, ULARGE *ended, ULARGE *kernel, ULARGE *user); // in 100 ns
void InitializeCriticalSection(CRITICAL_SECTION *c);
void EnterCriticalSection(CRITICAL_SECTION *c);
void LeaveCriticalSection(CRITICAL_SECTION *c);
i32 InterlockedIncrement(i32 *n);
i32 InterlockedDecrement(i32 *n);
i32 InterlockedExchange(i32 *n, i32 value);
HANDLE CreateEventW(void *security, BOOL manual, BOOL set, LPCWSTR name);
BOOL EventModify(HANDLE event, DWORD what);
DWORD WaitForSingleObject(HANDLE h, DWORD ms);
void Sleep(DWORD ms);
DWORD GetTickCount(void);
DWORD GetIdleTime(void);
BOOL QueryPerformanceCounter(LARGE *now);
BOOL QueryPerformanceFrequency(LARGE *in_a_second);

// ---- memory

#define MEM_COMMIT     0x1000
#define MEM_RELEASE    0x8000
#define PAGE_READWRITE 4
#define PAGE_NOCACHE   0x200

typedef struct {
    DWORD dwLength, dwMemoryLoad, dwTotalPhys, dwAvailPhys, dwTotalPageFile, dwAvailPageFile, dwTotalVirtual,
        dwAvailVirtual;
} MEMORYSTATUS;

void *VirtualAlloc(void *at, DWORD size, DWORD how, DWORD protection);
BOOL VirtualFree(void *at, DWORD size, DWORD how);
void *AllocPhysMem(DWORD size, DWORD protection, DWORD alignment, DWORD flags, DWORD *physical); // only in a driver
BOOL FreePhysMem(void *at);
void GlobalMemoryStatus(MEMORYSTATUS *m);
HANDLE CreateFileMappingW(HANDLE f, void *security, DWORD protection, DWORD size_high, DWORD size, LPCWSTR name);
void *MapViewOfFile(HANDLE map, DWORD access, DWORD from_high, DWORD from, u32 n);
BOOL UnmapViewOfFile(const void *at);
void CacheRangeFlush(void *at, DWORD n, DWORD what);
BOOL CeGenRandom(DWORD n, u8 *out);

// ---- windows

#define WS_POPUP         0x80000000u
#define WS_VISIBLE       0x10000000u
#define WS_EX_TOPMOST    8
#define WS_EX_NOACTIVATE 0x08000000u
#define SW_HIDE          0
#define SW_SHOW          5
#define PM_REMOVE        1
#define WM_PAINT         0x000F
#define WM_CLOSE         0x0010
#define WM_ERASEBKGND    0x0014
#define WM_MOUSEMOVE     0x0200
#define WM_LBUTTONDOWN   0x0201
#define WM_LBUTTONUP     0x0202
#define MB_OK            0
#define MB_YESNO         4
#define MB_SETFOREGROUND 0x10000
#define MB_TOPMOST       0x40000
#define IDYES            6

typedef struct {
    i32 left, top, right, bottom;
} RECT;

typedef struct {
    HWND hwnd;
    u32 message, wParam;
    i32 lParam;
    DWORD time;
    i32 x, y;
} MSG;

typedef struct {
    u32 style;
    i32 (*lpfnWndProc)(HWND, u32, u32, i32);
    i32 cbClsExtra, cbWndExtra;
    HINSTANCE hInstance;
    HANDLE hIcon, hCursor, hbrBackground;
    LPCWSTR lpszMenuName, lpszClassName;
} WNDCLASSW;

typedef struct {
    HANDLE hdc;
    BOOL fErase;
    RECT rcPaint;
    BOOL fRestore, fIncUpdate;
    u8 rgbReserved[32];
} PAINTSTRUCT;

u16 RegisterClassW(const WNDCLASSW *c);
HWND CreateWindowExW(DWORD more_style, LPCWSTR of_class, LPCWSTR title, DWORD style, i32 x, i32 y, i32 w, i32 h,
                     HWND parent, HANDLE menu, HINSTANCE instance, void *with);
BOOL DestroyWindow(HWND w);
BOOL ShowWindow(HWND w, i32 how);
BOOL IsWindowVisible(HWND w);
BOOL SetForegroundWindow(HWND w);
HWND FindWindowW(LPCWSTR of_class, LPCWSTR title);
HWND WindowFromPoint(i32 x, i32 y); // a POINT, which travels as two numbers
i32 GetClassNameW(HWND w, WCHAR *name, i32 n);
i32 GetWindowTextW(HWND w, WCHAR *title, i32 n);
DWORD GetWindowThreadProcessId(HWND w, DWORD *process);
HWND SetCapture(HWND w);
BOOL ReleaseCapture(void);
BOOL InvalidateRect(HWND w, const RECT *part, BOOL erase);
i32 DefWindowProcW(HWND w, u32 message, u32 wp, i32 lp);
i32 GetMessageW(MSG *m, HWND w, u32 first, u32 last); // -1: an error
BOOL PeekMessageW(MSG *m, HWND w, u32 first, u32 last, u32 remove);
BOOL TranslateMessage(const MSG *m);
i32 DispatchMessageW(const MSG *m);
BOOL PostMessageW(HWND w, u32 message, u32 wp, i32 lp);
u32 SendMessageTimeout(HWND w, u32 message, u32 wp, i32 lp, u32 flags, u32 ms, DWORD *answer);
BOOL InSendMessage(void);
DWORD MsgWaitForMultipleObjectsEx(DWORD n, HANDLE *h, DWORD ms, DWORD what, DWORD flags);
int MessageBoxW(HWND parent, LPCWSTR text, LPCWSTR title, u32 type);

// ---- drawing

#define RGB(r, g, b) ((u32)((r) | (g) << 8 | (b) << 16))
#define TRANSPARENT  1
#define DT_CENTER    1
#define DT_WORDBREAK 0x10
#define BI_BITFIELDS 3
#define SRCCOPY      0x00CC0020u

typedef struct {
    i32 lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
    u8 lfItalic, lfUnderline, lfStrikeOut, lfCharSet, lfOutPrecision, lfClipPrecision, lfQuality, lfPitchAndFamily;
    WCHAR lfFaceName[32];
} LOGFONTW;

// BITMAPINFOHEADER, and the masks of the three colours
typedef struct {
    u32 biSize;
    i32 biWidth, biHeight;
    u16 biPlanes, biBitCount;
    u32 biCompression, biSizeImage;
    i32 biXPelsPerMeter, biYPelsPerMeter;
    u32 biClrUsed, biClrImportant;
    u32 mask[3];
} BITMAPINFO565;

HANDLE GetDC(HWND w);
i32 ReleaseDC(HWND w, HANDLE dc);
HANDLE CreateCompatibleDC(HANDLE dc);
BOOL DeleteDC(HANDLE dc);
HANDLE BeginPaint(HWND w, PAINTSTRUCT *p);
BOOL EndPaint(HWND w, const PAINTSTRUCT *p);
HANDLE SelectObject(HANDLE dc, HANDLE object);
BOOL DeleteObject(HANDLE object);
HANDLE CreateSolidBrush(u32 colour);
HANDLE CreateFontIndirectW(const LOGFONTW *f);
HANDLE CreateDIBSection(HANDLE dc, const void *info, u32 usage, void **pixels, HANDLE map, DWORD at);
BOOL BitBlt(HANDLE to, i32 x, i32 y, i32 w, i32 h, HANDLE from, i32 from_x, i32 from_y, u32 how);
i32 FillRect(HANDLE dc, const RECT *r, HANDLE brush);
i32 DrawTextW(HANDLE dc, LPCWSTR text, i32 n, RECT *r, u32 how);
u32 SetTextColor(HANDLE dc, u32 colour);
i32 SetBkMode(HANDLE dc, i32 mode);
u32 GetPixel(HANDLE dc, i32 x, i32 y);
i32 ExtEscape(HANDLE dc, i32 code, i32 in_size, const void *in, i32 out_size, void *out);

// ---- sound

#define WAVE_MAPPER 0xFFFFFFFFu
#define WHDR_DONE   1

typedef struct {
    u16 wFormatTag, nChannels;
    u32 nSamplesPerSec, nAvgBytesPerSec;
    u16 nBlockAlign, wBitsPerSample, cbSize;
} WAVEFORMATEX;

typedef struct {
    char *lpData;
    u32 dwBufferLength, dwBytesRecorded, dwUser, dwFlags, dwLoops;
    void *lpNext;
    u32 reserved;
} WAVEHDR;

typedef struct {
    u16 wMid, wPid;
    u32 vDriverVersion;
    WCHAR szPname[32];
    u32 dwFormats;
    u16 wChannels, wReserved1;
    u32 dwSupport;
} WAVEOUTCAPS;

u32 waveOutGetNumDevs(void);
u32 waveOutGetDevCaps(u32 device, WAVEOUTCAPS *c, u32 size);
u32 waveOutGetVolume(u32 device, u32 *volume);
u32 waveOutOpen(HANDLE *out, u32 device, const WAVEFORMATEX *f, u32 callback, u32 with, u32 flags);
u32 waveOutPrepareHeader(HANDLE out, WAVEHDR *h, u32 size);
u32 waveOutUnprepareHeader(HANDLE out, WAVEHDR *h, u32 size);
u32 waveOutWrite(HANDLE out, WAVEHDR *h, u32 size);
u32 waveOutReset(HANDLE out);
u32 waveOutClose(HANDLE out);
u32 waveInOpen(HANDLE *in, u32 device, const WAVEFORMATEX *f, u32 callback, u32 with, u32 flags);
u32 waveInPrepareHeader(HANDLE in, WAVEHDR *h, u32 size);
u32 waveInUnprepareHeader(HANDLE in, WAVEHDR *h, u32 size);
u32 waveInAddBuffer(HANDLE in, WAVEHDR *h, u32 size);
u32 waveInStart(HANDLE in);
u32 waveInReset(HANDLE in);
u32 waveInClose(HANDLE in);

#endif
