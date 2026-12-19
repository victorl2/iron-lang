/* console_host.c: run a program in a console of its own and send that
 * console one control event (#2224).
 *
 *   console_host c|break|close asleep|awake PROGRAM OUT ERR RESULT
 *
 * PROGRAM is started in a new pseudoconsole with its standard output in
 * the file OUT and its standard error in ERR. When OUT holds the line
 * "ready" and, with "asleep", the main thread of the program waits (its
 * state as the system reports it: after "ready" the program's main thread
 * waits nowhere but in its sleep), the console is sent Ctrl+C or
 * Ctrl+Break, or is closed, which is what Windows does when the user
 * closes the window. The host then
 * waits for the program and writes "exit N" (the exit code, decimal) to
 * RESULT. Nothing is timed: a program that does not end runs into the
 * limit of the test that started the host.
 *
 * The host's own exit code is 0 when it did all that, whatever the
 * program did; otherwise it writes the step that failed and the system's
 * error to RESULT and exits with 1.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif

static const char *result_path;

static void finish(const char *text, int code) {
    FILE *f = fopen(result_path, "w");
    if (f) { fputs(text, f); fclose(f); }
    ExitProcess((UINT)code);
}

static void fail(const char *step) {
    char text[256];
    snprintf(text, sizeof text, "host: %s failed, error %lu\n", step, (unsigned long)GetLastError());
    finish(text, 1);
}

/* What the console draws must be read, or the console stops. */
static DWORD WINAPI drain(void *arg) {
    char buf[4096];
    DWORD n;
    while (ReadFile((HANDLE)arg, buf, sizeof buf, &n, NULL) && n > 0) {}
    return 0;
}

static BOOL WINAPI ignore_event(DWORD kind) {
    (void)kind;
    return TRUE;
}

static HANDLE open_for_child(const char *path) {
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    return CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

/* Whether the file has the line "ready". */
static int is_ready(const char *path) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char buf[4096];
    DWORD n = 0;
    BOOL ok = ReadFile(h, buf, sizeof buf - 1, &n, NULL);
    CloseHandle(h);
    if (!ok) return 0;
    buf[n] = 0;
    for (char *line = buf; line && *line; ) {
        if (strncmp(line, "ready", 5) == 0 && (line[5] == '\n' || line[5] == '\r')) return 1;
        line = strchr(line, '\n');
        if (line) line++;
    }
    return 0;
}

/* Whether a thread of a process is in a sleep or a wait it asked for
 * (thread state 5 "waiting", wait reason 4 "delay" or 6 "user request"),
 * from the system's list of processes. -1: the thread is not in the list. */
static int thread_waits(DWORD pid, DWORD tid) {
    static BYTE *buf;
    static ULONG size = 1 << 20;
    for (;;) {
        if (!buf) buf = (BYTE *)malloc(size);
        if (!buf) return -1;
        ULONG need = 0;
        NTSTATUS st = NtQuerySystemInformation(SystemProcessInformation, buf, size, &need);
        if (st == 0) break;
        if (st != (NTSTATUS)0xC0000004) return -1;   /* not "the buffer is too small" */
        free(buf);
        buf = NULL;
        size = need + (1 << 16);
    }
    for (SYSTEM_PROCESS_INFORMATION *p = (SYSTEM_PROCESS_INFORMATION *)buf;;
         p = (SYSTEM_PROCESS_INFORMATION *)((BYTE *)p + p->NextEntryOffset)) {
        if ((DWORD)(ULONG_PTR)p->UniqueProcessId == pid) {
            SYSTEM_THREAD_INFORMATION *t = (SYSTEM_THREAD_INFORMATION *)(p + 1);
            for (ULONG i = 0; i < p->NumberOfThreads; i++) {
                if ((DWORD)(ULONG_PTR)t[i].ClientId.UniqueThread == tid) {
                    return t[i].ThreadState == 5 && (t[i].WaitReason == 4 || t[i].WaitReason == 6);
                }
            }
            return -1;
        }
        if (p->NextEntryOffset == 0) return -1;
    }
}

int main(int argc, char **argv) {
    if (argc != 7) {
        fprintf(stderr, "usage: console_host c|break|close asleep|awake PROGRAM OUT ERR RESULT\n");
        return 2;
    }
    const char *mode = argv[1];
    int asleep = strcmp(argv[2], "asleep") == 0;
    argv += 1;   /* PROGRAM OUT ERR RESULT are argv[2] to argv[5] below */
    result_path = argv[5];
    if (!asleep && strcmp(argv[1], "awake") != 0) finish("host: asleep or awake\n", 2);
    if (strcmp(mode, "c") != 0 && strcmp(mode, "break") != 0 && strcmp(mode, "close") != 0) {
        finish("host: the mode is c, break or close\n", 2);
    }

    /* A process started with Ctrl+C ignored hands that on to its children. */
    SetConsoleCtrlHandler(NULL, FALSE);

    HANDLE in_read, in_write, out_read, out_write;
    if (!CreatePipe(&in_read, &in_write, NULL, 0)) fail("CreatePipe");
    if (!CreatePipe(&out_read, &out_write, NULL, 0)) fail("CreatePipe");
    COORD size = { 120, 30 };
    HPCON console;
    HRESULT hr = CreatePseudoConsole(size, in_read, out_write, 0, &console);
    if (FAILED(hr)) { SetLastError((DWORD)hr); fail("CreatePseudoConsole"); }
    CloseHandle(in_read);
    CloseHandle(out_write);
    HANDLE drainer = CreateThread(NULL, 0, drain, out_read, 0, NULL);
    if (!drainer) fail("CreateThread");

    HANDLE out = open_for_child(argv[3]);
    HANDLE err = open_for_child(argv[4]);
    if (out == INVALID_HANDLE_VALUE || err == INVALID_HANDLE_VALUE) fail("CreateFile");

    STARTUPINFOEXA si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = NULL;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = err;
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(bytes);
    if (!si.lpAttributeList || !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes))
        fail("InitializeProcThreadAttributeList");
    if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   console, sizeof console, NULL, NULL))
        fail("UpdateProcThreadAttribute");

    char command[2048];
    snprintf(command, sizeof command, "\"%s\"", argv[2]);
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                        NULL, NULL, &si.StartupInfo, &pi))
        fail("CreateProcess");
    CloseHandle(out);
    CloseHandle(err);
    CloseHandle(pi.hThread);

    /* Wait for the program to say it is ready, and then for its main
     * thread to be in its sleep: waits on what the program did. */
    for (;;) {
        if (is_ready(argv[3])) {
            if (!asleep) break;
            int waits = thread_waits(pi.dwProcessId, pi.dwThreadId);
            if (waits < 0 && WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT)
                finish("host: the main thread of the program is not in the system's list\n", 1);
            if (waits == 1) break;
        }
        if (WaitForSingleObject(pi.hProcess, 20) != WAIT_TIMEOUT) {
            finish("host: the program ended before it was ready\n", 1);
        }
    }

    if (strcmp(mode, "close") == 0) {
        /* Every process of the console gets CTRL_CLOSE_EVENT. On systems
         * where this call waits for them, it returns when the program has
         * ended or Windows has ended it. */
        ClosePseudoConsole(console);
    } else {
        /* An event can only be sent to the console the sender is in. */
        FreeConsole();
        if (!AttachConsole(pi.dwProcessId)) fail("AttachConsole");
        if (!SetConsoleCtrlHandler(ignore_event, TRUE)) fail("SetConsoleCtrlHandler");
        if (!GenerateConsoleCtrlEvent(strcmp(mode, "c") == 0 ? CTRL_C_EVENT : CTRL_BREAK_EVENT, 0))
            fail("GenerateConsoleCtrlEvent");
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    if (!GetExitCodeProcess(pi.hProcess, &code)) fail("GetExitCodeProcess");
    char text[64];
    snprintf(text, sizeof text, "exit %lu\n", (unsigned long)code);
    finish(text, 0);
    return 0;
}
