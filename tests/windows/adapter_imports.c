/* adapter_imports.c - calls every kernel32 function the Windows runtime
 * bundle ships for C adapters (adapter_kernel32 in
 * scripts/rt/build_windows_bundle.sh). The bundle script links it with only
 * the bundle and runs it; tests/windows/adapter_imports.py checks that its
 * imports equal that list and runs it under Wine on Linux.
 *
 * No headers: it must build with -ffreestanding -nostdinc like the entry
 * object. Each failed check returns its own exit code. */

#define WINAPI __declspec(dllimport) __stdcall

typedef void *HANDLE;
typedef unsigned long DWORD;
typedef int BOOL;
typedef unsigned __int64 SIZE_T;
typedef struct { void *ptr; } SRWLOCK;
typedef union { struct { DWORD low; long high; } parts; __int64 quad; } LARGE_INTEGER;
typedef struct {
    DWORD cb, PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage,
        QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage;
} PROCESS_MEMORY_COUNTERS;

WINAPI HANDLE LoadLibraryW(const unsigned short *name);
WINAPI HANDLE LoadLibraryExW(const unsigned short *name, HANDLE file, DWORD flags);
WINAPI void *GetProcAddress(HANDLE module, const char *name);
WINAPI BOOL FreeLibrary(HANDLE module);
WINAPI DWORD GetLastError(void);
WINAPI int MultiByteToWideChar(unsigned cp, DWORD flags, const char *s, int n,
                               unsigned short *w, int wn);
WINAPI int WideCharToMultiByte(unsigned cp, DWORD flags, const unsigned short *w, int wn,
                               char *s, int n, const char *dflt, BOOL *used);
WINAPI BOOL QueryPerformanceCounter(LARGE_INTEGER *count);
WINAPI BOOL QueryPerformanceFrequency(LARGE_INTEGER *freq);
WINAPI void InitializeSRWLock(SRWLOCK *lock);
WINAPI void AcquireSRWLockExclusive(SRWLOCK *lock);
WINAPI void AcquireSRWLockShared(SRWLOCK *lock);
WINAPI void ReleaseSRWLockExclusive(SRWLOCK *lock);
WINAPI void ReleaseSRWLockShared(SRWLOCK *lock);
WINAPI unsigned char TryAcquireSRWLockExclusive(SRWLOCK *lock);
WINAPI unsigned char TryAcquireSRWLockShared(SRWLOCK *lock);
WINAPI HANDLE GetCurrentProcess(void);
WINAPI DWORD GetCurrentProcessId(void);
WINAPI BOOL GetProcessHandleCount(HANDLE process, DWORD *count);
WINAPI BOOL K32GetProcessMemoryInfo(HANDLE process, PROCESS_MEMORY_COUNTERS *pmc, DWORD cb);
WINAPI void Sleep(DWORD ms);

#define CP_UTF8 65001u
#define ERROR_MOD_NOT_FOUND 126u

static const unsigned short kernel32_name[] = {
    'k', 'e', 'r', 'n', 'e', 'l', '3', '2', '.', 'd', 'l', 'l', 0};
static const unsigned short missing_name[] = {
    'i', 'r', 'o', 'n', '_', 'n', 'o', '_', 's', 'u', 'c', 'h', '.', 'd', 'l', 'l', 0};

int main(void) {
    HANDLE module = LoadLibraryW(kernel32_name);
    if (!module) return 10;
    if (!GetProcAddress(module, "GetLastError")) return 11;
    if (!FreeLibrary(module)) return 12;
    module = LoadLibraryExW(kernel32_name, 0, 0);
    if (!module) return 13;
    if (!FreeLibrary(module)) return 14;
    if (LoadLibraryW(missing_name)) return 15;
    if (GetLastError() != ERROR_MOD_NOT_FOUND) return 16;

    /* "Iron é ✓": one-, two- and three-byte UTF-8 sequences. */
    static const char text[] = "Iron \xc3\xa9 \xe2\x9c\x93";
    const int len = (int)sizeof text - 1;
    unsigned short wide[32];
    char back[64];
    int wn = MultiByteToWideChar(CP_UTF8, 0, text, len, wide, 32);
    if (wn != 8) return 20;
    int bn = WideCharToMultiByte(CP_UTF8, 0, wide, wn, back, (int)sizeof back, 0, 0);
    if (bn != len) return 21;
    for (int i = 0; i < len; i++)
        if (back[i] != text[i]) return 22;

    LARGE_INTEGER freq, t0, t1;
    if (!QueryPerformanceFrequency(&freq) || freq.quad <= 0) return 30;
    if (!QueryPerformanceCounter(&t0)) return 31;
    Sleep(1);
    if (!QueryPerformanceCounter(&t1) || t1.quad < t0.quad) return 32;

    SRWLOCK lock;
    InitializeSRWLock(&lock);
    AcquireSRWLockShared(&lock);
    ReleaseSRWLockShared(&lock);
    AcquireSRWLockExclusive(&lock);
    ReleaseSRWLockExclusive(&lock);
    if (!TryAcquireSRWLockExclusive(&lock)) return 40;
    ReleaseSRWLockExclusive(&lock);
    if (!TryAcquireSRWLockShared(&lock)) return 41;
    ReleaseSRWLockShared(&lock);

    if (GetCurrentProcessId() == 0) return 50;
    HANDLE self = GetCurrentProcess();
    DWORD handles = 0;
    /* Wine 9 succeeds and reports 0 handles, so only the result is checked. */
    if (!GetProcessHandleCount(self, &handles)) return 51;
    PROCESS_MEMORY_COUNTERS pmc;
    if (!K32GetProcessMemoryInfo(self, &pmc, (DWORD)sizeof pmc) || pmc.WorkingSetSize == 0)
        return 52;
    return 0;
}

#ifdef ADAPTER_IMPORTS_ENTRY
/* tests/windows/adapter_imports.py links without the bundle's entry object.
 * Returning from an entry point need not end a Windows 10 process while the
 * loader's worker threads run, so end it explicitly. */
WINAPI void ExitProcess(unsigned code);
void adapter_imports_entry(void) { ExitProcess((unsigned)main()); }
#endif
