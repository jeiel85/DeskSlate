// Opportunistic locks: what holds a file open while nobody else minds hears of those who do, before they go on.
// Run with arguments it is the other process: oplocks.exe WHAT FILE
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <winioctl.h>
#include <cstdio>
#include <cwchar>
#include <initializer_list>

static const wchar_t* const kFile = L"C:\\t\\oplock.dat";
static const DWORD kAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

static int other(const wchar_t* what, const wchar_t* file) {
    auto open = [&](DWORD access, DWORD how = OPEN_EXISTING) { return CreateFileW(file, access, kAll, nullptr, how, 0, nullptr); };
    auto is = [&](const wchar_t* w) { return !wcscmp(what, w); };
    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD n;
    if (is(L"hold")) {  // has a lock, lets nobody write, and never answers
        h = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        REQUEST_OPLOCK_INPUT_BUFFER in{REQUEST_OPLOCK_CURRENT_VERSION, sizeof in, OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE, REQUEST_OPLOCK_INPUT_FLAG_REQUEST};
        REQUEST_OPLOCK_OUTPUT_BUFFER out{};
        OVERLAPPED o{};
        DeviceIoControl(h, FSCTL_REQUEST_OPLOCK, &in, sizeof in, &out, sizeof out, &n, &o);
        SetEvent(OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\oplocks.held"));
        Sleep(30000);
        return 0;
    }
    if (is(L"delete")) return DeleteFileW(file) ? 0 : GetLastError();
    if (is(L"rename")) return MoveFileW(file, L"C:\\t\\oplock2.dat") ? 0 : GetLastError();
    if (is(L"replace")) h = open(GENERIC_WRITE, CREATE_ALWAYS);
    else if (is(L"read")) h = open(GENERIC_READ);
    else if (is(L"attributes")) h = open(FILE_READ_ATTRIBUTES);
    else h = open(GENERIC_READ | GENERIC_WRITE);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    if (is(L"read") && !ReadFile(h, &n, 1, &n, nullptr)) return GetLastError();
    if (is(L"write") && !WriteFile(h, "x", 1, &n, nullptr)) return GetLastError();
    if (is(L"lock") && !LockFile(h, 0, 0, 1, 0)) return GetLastError();
    if (is(L"map")) CloseHandle(CreateFileMappingW(h, nullptr, PAGE_READWRITE, 0, 0, nullptr));
    if (is(L"shorten") && !SetEndOfFile(h)) return GetLastError();
    CloseHandle(h);
    return 0;
}

static wchar_t g_self[MAX_PATH];

static HANDLE start(const wchar_t* what) {
    wchar_t line[600];
    swprintf(line, 600, L"\"%ls\" %ls %ls", g_self, what, kFile);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, line, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return nullptr;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

static DWORD ended(HANDLE p) {
    DWORD code = ~0u;
    if (WaitForSingleObject(p, 20000) != WAIT_OBJECT_0) TerminateProcess(p, code);
    else GetExitCodeProcess(p, &code);
    CloseHandle(p);
    return code;
}

// A file that is open with a request for a lock on it.
struct Holder {
    HANDLE file = INVALID_HANDLE_VALUE;
    OVERLAPPED o{};
    REQUEST_OPLOCK_OUTPUT_BUFFER out{};

    explicit Holder(DWORD share = kAll, DWORD flags = FILE_FLAG_OVERLAPPED, DWORD access = GENERIC_READ) {
        file = CreateFileW(kFile, access, share, nullptr, OPEN_EXISTING, flags, nullptr);
        o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~Holder() {
        close();
        CloseHandle(o.hEvent);
    }
    void close() {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
    }
    DWORD ask(DWORD level, DWORD flags = REQUEST_OPLOCK_INPUT_FLAG_REQUEST) {
        REQUEST_OPLOCK_INPUT_BUFFER in{REQUEST_OPLOCK_CURRENT_VERSION, sizeof in, level, flags};
        DWORD n = 0;
        out = {};
        return DeviceIoControl(file, FSCTL_REQUEST_OPLOCK, &in, sizeof in, &out, sizeof out, &n, &o) ? 0 : GetLastError();
    }
    bool broken(DWORD ms = 0) { return WaitForSingleObject(o.hEvent, ms) == WAIT_OBJECT_0; }
    void tell(const char* what) {
        if (!broken()) {
            printf("%s: holds\n", what);
            return;
        }
        printf("%s: %08lx, %lu bytes", what, static_cast<unsigned long>(o.Internal), static_cast<unsigned long>(o.InternalHigh));
        if (o.InternalHigh) printf(", from %lu to %lu, flags %lu", out.OriginalOplockLevel, out.NewOplockLevel, out.Flags);
        if (out.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_MODES_PROVIDED) printf(", access %lx, share %x", out.AccessMode, out.ShareMode);
        printf("\n");
    }
};

static const DWORD R = OPLOCK_LEVEL_CACHE_READ, RH = OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_HANDLE;

static void fresh() {
    DeleteFileW(L"C:\\t\\oplock2.dat");
    HANDLE h = CreateFileW(kFile, GENERIC_WRITE, kAll, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD n;
    WriteFile(h, "0123456789", 10, &n, nullptr);
    CloseHandle(h);
}

// What another process does to a file whose holder lets everybody in: does it wait, and what does the holder hear?
static void meets(DWORD level, const wchar_t* what) {
    fresh();
    Holder a;
    const DWORD asked = a.ask(level);
    HANDLE p = start(what);
    const bool waits = WaitForSingleObject(p, 1500) == WAIT_TIMEOUT;
    char name[60];
    snprintf(name, sizeof name, "level %lu, %ls%s", level, what, waits ? " (waits)" : "");
    if (asked != ERROR_IO_PENDING) printf("asked: %lu\n", asked);
    a.tell(name);
    a.close();
    if (DWORD e = ended(p)) printf("  the other: %lu\n", e);
}

static DWORD WINAPI opens(void*) {
    HANDLE h = CreateFileW(kFile, GENERIC_WRITE, kAll, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    CloseHandle(h);
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 3) return other(argv[1], argv[2]);
    setvbuf(stdout, nullptr, _IONBF, 0);
    GetModuleFileNameW(nullptr, g_self, MAX_PATH);

    fresh();
    {
        Holder a(kAll, 0);
        a.o.hEvent = nullptr;
        printf("not overlapped: %lu\n", a.ask(RH));
    }
    {
        Holder a;
        printf("asks: %lu\n", a.ask(RH));
        a.tell("asked");
        printf("wrong level: %lu\n", Holder().ask(OPLOCK_LEVEL_CACHE_HANDLE));
        printf("no level: %lu\n", Holder().ask(0));
        printf("asks and answers at once: %lu\n", Holder().ask(RH, REQUEST_OPLOCK_INPUT_FLAG_REQUEST | REQUEST_OPLOCK_INPUT_FLAG_ACK));
        printf("nothing to answer: %lu\n", Holder().ask(0, REQUEST_OPLOCK_INPUT_FLAG_ACK));
        Holder b;
        printf("another asks: %lu\n", b.ask(RH));
        a.tell("the first");
        a.close();
        a.tell("closed");
        printf("cancel: %d\n", CancelIoEx(b.file, &b.o));
        b.broken(2000);
        b.tell("cancelled");
        printf("asks again: %lu\n", b.ask(R));
        REQUEST_OPLOCK_OUTPUT_BUFFER out{};
        OVERLAPPED o{};
        o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        REQUEST_OPLOCK_INPUT_BUFFER in{REQUEST_OPLOCK_CURRENT_VERSION, sizeof in, RH, REQUEST_OPLOCK_INPUT_FLAG_REQUEST};
        DWORD n;
        const BOOL ok = DeviceIoControl(b.file, FSCTL_REQUEST_OPLOCK, &in, sizeof in, &out, sizeof out, &n, &o);
        printf("asks for more: %lu\n", ok ? 0 : GetLastError());
        b.tell("what it had");
        b.close();
        printf("closed: %08lx\n", static_cast<unsigned long>(o.Internal));
        CloseHandle(o.hEvent);
    }

    for (DWORD level : {R, RH})
        for (const wchar_t* what : {L"attributes", L"read", L"open", L"write", L"shorten", L"lock", L"map", L"replace", L"rename", L"delete"}) meets(level, what);

    // One that lets nobody write.
    fresh();
    {
        Holder a(FILE_SHARE_READ);
        a.ask(RH);
        HANDLE p = start(L"write");
        printf("in the way: %d\n", a.broken(5000));
        a.tell("in the way");
        printf("the other waits: %d\n", WaitForSingleObject(p, 300) == WAIT_TIMEOUT);
        a.close();
        printf("out of the way: %lu\n", ended(p));
    }
    fresh();
    {
        Holder a(FILE_SHARE_READ);
        a.ask(RH);
        HANDLE p = start(L"write");
        a.broken(5000);
        ResetEvent(a.o.hEvent);
        printf("answers, but stays: %lu\n", a.ask(R, REQUEST_OPLOCK_INPUT_FLAG_ACK));
        printf("the other: %lu\n", ended(p));
        a.tell("has now");
        printf("answers twice: %lu\n", Holder(FILE_SHARE_READ).ask(0, REQUEST_OPLOCK_INPUT_FLAG_ACK));
    }
    fresh();
    {   // two in the way: both have to go
        Holder a(FILE_SHARE_READ), b(FILE_SHARE_READ);
        a.ask(RH);
        b.ask(RH);
        HANDLE p = start(L"write");
        printf("both hear of it: %d %d\n", a.broken(5000), b.broken(5000));
        a.close();
        printf("one is gone, the other process waits: %d\n", WaitForSingleObject(p, 300) == WAIT_TIMEOUT);
        b.close();
        printf("both are gone: %lu\n", ended(p));
    }
    fresh();
    {   // who waited comes at once, and finds it closed each time
        int opened = 0;
        for (int i = 0; i < 300; i++) {
            Holder a(FILE_SHARE_READ);
            a.ask(RH);
            HANDLE t = CreateThread(nullptr, 0, opens, nullptr, 0, nullptr);
            a.broken(5000);
            a.close();
            DWORD code = ~0u;
            WaitForSingleObject(t, 20000);
            GetExitCodeThread(t, &code);
            CloseHandle(t);
            opened += !code;
        }
        printf("closed, and opened at once: %d of 300\n", opened);
    }
    fresh();
    {   // one that never answers, until it dies
        HANDLE held = CreateEventW(nullptr, TRUE, FALSE, L"Local\\oplocks.held");
        HANDLE holder = start(L"hold");
        WaitForSingleObject(held, 10000);
        HANDLE p = start(L"write");
        printf("no answer, the other process waits: %d\n", WaitForSingleObject(p, 1500) == WAIT_TIMEOUT);
        TerminateProcess(holder, 0);
        printf("the one with the lock is dead: %lu\n", ended(p));
        CloseHandle(holder);
        CloseHandle(held);
    }
    fresh();
    {   // its own handle breaks nothing
        Holder a(kAll, FILE_FLAG_OVERLAPPED, GENERIC_READ | GENERIC_WRITE);
        a.ask(RH);
        OVERLAPPED o{};
        o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD n = 0;
        if (!WriteFile(a.file, "y", 1, nullptr, &o)) GetOverlappedResult(a.file, &o, &n, TRUE);
        CloseHandle(o.hEvent);
        a.tell("writes itself");
    }
    DeleteFileW(kFile);
    return 0;
}
