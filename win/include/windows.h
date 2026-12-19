/* Minimal Win32 declarations used by the Screamer 2 runtime (x86). */
#pragma once
#include "_crt.h"
#define WINAPI __stdcall
#define CALLBACK __stdcall
#define WINIMP __declspec(dllimport)
typedef int BOOL; typedef unsigned char BYTE; typedef unsigned short WORD; typedef unsigned long DWORD;
typedef long LONG; typedef unsigned int UINT; typedef void *HANDLE, *HWND, *HDC, *HGLRC, *HINSTANCE, *HMODULE, *HICON, *HCURSOR, *HBRUSH, *HMENU, *LPVOID;
typedef const char *LPCSTR; typedef char *LPSTR;
#ifdef _WIN64   /* LLP64: pointer-sized types are 64-bit, long stays 32-bit */
typedef unsigned long long WPARAM; typedef long long LPARAM; typedef long long LRESULT;
typedef unsigned long long ULONG_PTR, SIZE_T; typedef long long LONGLONG;
#else
typedef unsigned int WPARAM; typedef long LPARAM; typedef long LRESULT;
typedef unsigned long ULONG_PTR, SIZE_T; typedef long long LONGLONG;
#endif
typedef union { struct { DWORD LowPart; LONG HighPart; } u; LONGLONG QuadPart; } LARGE_INTEGER;
#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(long)-1)
#define MAX_PATH 260

/* memory */
#define MEM_COMMIT 0x1000
#define MEM_RESERVE 0x2000
#define MEM_RELEASE 0x8000
#define PAGE_EXECUTE_READWRITE 0x40
#define PAGE_EXECUTE_READ 0x20
#define PAGE_READWRITE 0x04
WINIMP LPVOID WINAPI VirtualAlloc(LPVOID, SIZE_T, DWORD, DWORD);
WINIMP BOOL WINAPI VirtualProtect(LPVOID, SIZE_T, DWORD, DWORD *);
WINIMP BOOL WINAPI VirtualFree(LPVOID, SIZE_T, DWORD);

/* exceptions / threads */
#ifdef _WIN64
/* x64 CONTEXT: only read (crash logger); layout up to Rip as in winnt.h */
typedef unsigned long long DWORD64;
typedef struct __attribute__((aligned(16))) _CONTEXT {
    DWORD64 P1Home, P2Home, P3Home, P4Home, P5Home, P6Home;
    DWORD ContextFlags, MxCsr; WORD SegCs, SegDs, SegEs, SegFs, SegGs, SegSs; DWORD EFlags;
    DWORD64 Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
    DWORD64 Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8, R9, R10, R11, R12, R13, R14, R15, Rip;
    BYTE FltSave[512]; BYTE VectorRegister[26 * 16]; DWORD64 VectorControl, DebugControl, LastBranchToRip, LastBranchFromRip, LastExceptionToRip, LastExceptionFromRip;
} CONTEXT;
#else
typedef struct { DWORD ControlWord, StatusWord, TagWord, ErrorOffset, ErrorSelector, DataOffset, DataSelector; BYTE RegisterArea[80]; DWORD Spare0; } FLOATING_SAVE_AREA;
typedef struct _CONTEXT {
    DWORD ContextFlags, Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
    FLOATING_SAVE_AREA FloatSave;
    DWORD SegGs, SegFs, SegEs, SegDs, Edi, Esi, Ebx, Edx, Ecx, Eax, Ebp, Eip, SegCs, EFlags, Esp, SegSs;
    BYTE ExtendedRegisters[512];
} CONTEXT;
#define CONTEXT_i386 0x00010000
#define CONTEXT_CONTROL (CONTEXT_i386 | 0x01)
#define CONTEXT_INTEGER (CONTEXT_i386 | 0x02)
#define CONTEXT_SEGMENTS (CONTEXT_i386 | 0x04)
#define CONTEXT_FULL (CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_SEGMENTS)
#endif
typedef struct _EXCEPTION_RECORD { DWORD ExceptionCode, ExceptionFlags; struct _EXCEPTION_RECORD *ExceptionRecord; void *ExceptionAddress; DWORD NumberParameters; ULONG_PTR ExceptionInformation[15]; } EXCEPTION_RECORD;
typedef struct { EXCEPTION_RECORD *ExceptionRecord; CONTEXT *ContextRecord; } EXCEPTION_POINTERS;
typedef LONG (WINAPI *PVECTORED_EXCEPTION_HANDLER)(EXCEPTION_POINTERS *);
#define EXCEPTION_CONTINUE_EXECUTION (-1)
#define EXCEPTION_CONTINUE_SEARCH 0
#define EXCEPTION_ACCESS_VIOLATION 0xC0000005u
#define EXCEPTION_PRIV_INSTRUCTION 0xC0000096u
#define EXCEPTION_ILLEGAL_INSTRUCTION 0xC000001Du
#define EXCEPTION_SINGLE_STEP 0x80000004u
#define EXCEPTION_BREAKPOINT 0x80000003u
#define EXCEPTION_INT_DIVIDE_BY_ZERO 0xC0000094u
WINIMP void *WINAPI AddVectoredExceptionHandler(UINT, PVECTORED_EXCEPTION_HANDLER);
typedef DWORD (WINAPI *LPTHREAD_START_ROUTINE)(LPVOID);
WINIMP HANDLE WINAPI CreateThread(void *, SIZE_T, LPTHREAD_START_ROUTINE, LPVOID, DWORD, DWORD *);
WINIMP DWORD WINAPI SuspendThread(HANDLE);
WINIMP DWORD WINAPI ResumeThread(HANDLE);
WINIMP BOOL WINAPI GetThreadContext(HANDLE, CONTEXT *);
WINIMP BOOL WINAPI SetThreadContext(HANDLE, const CONTEXT *);
WINIMP HANDLE WINAPI GetCurrentThread(void);
WINIMP HANDLE WINAPI GetCurrentProcess(void);
WINIMP BOOL WINAPI DuplicateHandle(HANDLE, HANDLE, HANDLE, HANDLE *, DWORD, BOOL, DWORD);
#define DUPLICATE_SAME_ACCESS 2
WINIMP BOOL WINAPI SetThreadPriority(HANDLE, int);
#define THREAD_PRIORITY_TIME_CRITICAL 15
WINIMP void WINAPI Sleep(DWORD);
WINIMP DWORD WINAPI GetTickCount(void);
WINIMP BOOL WINAPI QueryPerformanceCounter(LARGE_INTEGER *);
WINIMP BOOL WINAPI QueryPerformanceFrequency(LARGE_INTEGER *);
WINIMP void WINAPI ExitProcess(UINT);
WINIMP LPSTR WINAPI GetCommandLineA(void);
WINIMP DWORD WINAPI GetModuleFileNameA(HMODULE, LPSTR, DWORD);
WINIMP HMODULE WINAPI GetModuleHandleA(LPCSTR);
WINIMP HMODULE WINAPI LoadLibraryA(LPCSTR);
WINIMP void *WINAPI GetProcAddress(HMODULE, LPCSTR);
WINIMP DWORD WINAPI GetLastError(void);
WINIMP void WINAPI OutputDebugStringA(LPCSTR);
WINIMP DWORD WINAPI GetFileAttributesA(LPCSTR);
WINIMP BOOL WINAPI DeleteFileA(LPCSTR);
WINIMP BOOL WINAPI TerminateProcess(HANDLE, UINT);
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
typedef struct { void *DebugInfo; LONG LockCount, RecursionCount; HANDLE OwningThread, LockSemaphore; ULONG_PTR SpinCount; } CRITICAL_SECTION;
WINIMP void WINAPI InitializeCriticalSection(CRITICAL_SECTION *);
WINIMP void WINAPI EnterCriticalSection(CRITICAL_SECTION *);
WINIMP void WINAPI LeaveCriticalSection(CRITICAL_SECTION *);

/* find files */
typedef struct { DWORD dwLowDateTime, dwHighDateTime; } FILETIME;
typedef struct { DWORD dwFileAttributes; FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime; DWORD nFileSizeHigh, nFileSizeLow, dwReserved0, dwReserved1; char cFileName[MAX_PATH]; char cAlternateFileName[14]; } WIN32_FIND_DATAA;
#define FILE_ATTRIBUTE_DIRECTORY 0x10
WINIMP HANDLE WINAPI FindFirstFileA(LPCSTR, WIN32_FIND_DATAA *);
WINIMP BOOL WINAPI FindNextFileA(HANDLE, WIN32_FIND_DATAA *);
WINIMP BOOL WINAPI FindClose(HANDLE);

/* windows */
typedef LRESULT (CALLBACK *WNDPROC)(HWND, UINT, WPARAM, LPARAM);
typedef struct { UINT style; WNDPROC lpfnWndProc; int cbClsExtra, cbWndExtra; HINSTANCE hInstance; HICON hIcon; HCURSOR hCursor; HBRUSH hbrBackground; LPCSTR lpszMenuName, lpszClassName; } WNDCLASSA;
typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { LONG x, y; } POINT;
typedef struct { HWND hwnd; UINT message; WPARAM wParam; LPARAM lParam; DWORD time; POINT pt; } MSG;
#define CS_OWNDC 0x20
#define WS_OVERLAPPEDWINDOW 0x00CF0000
#define WS_POPUP 0x80000000
#define WS_VISIBLE 0x10000000
#define CW_USEDEFAULT ((int)0x80000000)
#define SW_SHOW 5
#define PM_REMOVE 1
#define WM_DESTROY 0x0002
#define WM_CLOSE 0x0010
#define WM_KEYDOWN 0x0100
#define WM_KEYUP 0x0101
#define WM_SYSKEYDOWN 0x0104
#define WM_SYSKEYUP 0x0105
#define WM_QUIT 0x0012
#define GWL_STYLE (-16)
#define SWP_FRAMECHANGED 0x20
#define SWP_NOZORDER 0x4
#define SM_CXSCREEN 0
#define SM_CYSCREEN 1
#define IDC_ARROW ((LPCSTR)32512)
#define MB_ICONERROR 0x10
WINIMP BOOL WINAPI RegisterClassA(const WNDCLASSA *);
WINIMP HWND WINAPI CreateWindowExA(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
WINIMP LRESULT WINAPI DefWindowProcA(HWND, UINT, WPARAM, LPARAM);
WINIMP BOOL WINAPI ShowWindow(HWND, int);
WINIMP BOOL WINAPI PeekMessageA(MSG *, HWND, UINT, UINT, UINT);
WINIMP BOOL WINAPI TranslateMessage(const MSG *);
WINIMP LRESULT WINAPI DispatchMessageA(const MSG *);
WINIMP HDC WINAPI GetDC(HWND);
WINIMP HCURSOR WINAPI LoadCursorA(HINSTANCE, LPCSTR);
WINIMP BOOL WINAPI AdjustWindowRect(RECT *, DWORD, BOOL);
WINIMP BOOL WINAPI GetClientRect(HWND, RECT *);
WINIMP BOOL WINAPI SetWindowTextA(HWND, LPCSTR);
WINIMP int WINAPI MessageBoxA(HWND, LPCSTR, LPCSTR, UINT);
WINIMP LONG WINAPI SetWindowLongA(HWND, int, LONG);
WINIMP BOOL WINAPI SetWindowPos(HWND, HWND, int, int, int, int, UINT);
WINIMP int WINAPI GetSystemMetrics(int);
WINIMP int WINAPI ShowCursor(BOOL);

/* GDI / WGL */
typedef struct { WORD nSize, nVersion; DWORD dwFlags; BYTE iPixelType, cColorBits, cRedBits, cRedShift, cGreenBits, cGreenShift, cBlueBits, cBlueShift, cAlphaBits, cAlphaShift, cAccumBits, cAccumRedBits, cAccumGreenBits, cAccumBlueBits, cAccumAlphaBits, cDepthBits, cStencilBits, cAuxBuffers, iLayerType, bReserved; DWORD dwLayerMask, dwVisibleMask, dwDamageMask; } PIXELFORMATDESCRIPTOR;
#define PFD_DRAW_TO_WINDOW 4
#define PFD_SUPPORT_OPENGL 0x20
#define PFD_DOUBLEBUFFER 1
WINIMP int WINAPI ChoosePixelFormat(HDC, const PIXELFORMATDESCRIPTOR *);
WINIMP BOOL WINAPI SetPixelFormat(HDC, int, const PIXELFORMATDESCRIPTOR *);
WINIMP BOOL WINAPI SwapBuffers(HDC);
WINIMP HGLRC WINAPI wglCreateContext(HDC);
WINIMP BOOL WINAPI wglMakeCurrent(HDC, HGLRC);
WINIMP BOOL WINAPI wglDeleteContext(HGLRC);
WINIMP void *WINAPI wglGetProcAddress(LPCSTR);

/* winmm */
typedef struct { WORD wFormatTag, nChannels; DWORD nSamplesPerSec, nAvgBytesPerSec; WORD nBlockAlign, wBitsPerSample, cbSize; } WAVEFORMATEX;
typedef struct wavehdr_tag { LPSTR lpData; DWORD dwBufferLength, dwBytesRecorded; ULONG_PTR dwUser; DWORD dwFlags, dwLoops; struct wavehdr_tag *lpNext; ULONG_PTR reserved; } WAVEHDR;
typedef void *HWAVEOUT;
#define WAVE_MAPPER ((UINT)-1)
#define WAVE_FORMAT_PCM 1
#define WHDR_DONE 1
#define CALLBACK_NULL 0
WINIMP UINT WINAPI waveOutOpen(HWAVEOUT *, UINT, const WAVEFORMATEX *, ULONG_PTR, ULONG_PTR, DWORD);
WINIMP UINT WINAPI waveOutPrepareHeader(HWAVEOUT, WAVEHDR *, UINT);
WINIMP UINT WINAPI waveOutWrite(HWAVEOUT, WAVEHDR *, UINT);
WINIMP UINT WINAPI timeBeginPeriod(UINT);
