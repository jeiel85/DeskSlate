// A service starts a console program. On Windows services have a session of their own: the program has a console, and nobody
// sees a window of it.
#include <windows.h>

#include <cstdio>

static const wchar_t kName[] = L"pntunseen", kSaid[] = L"C:\\Windows\\Temp\\pntunseen.txt";
static SERVICE_STATUS_HANDLE g_status;
static HANDLE g_stop;

static void state(DWORD s) {
    SERVICE_STATUS st{SERVICE_WIN32_OWN_PROCESS, s, s == SERVICE_RUNNING ? DWORD(SERVICE_ACCEPT_STOP) : 0, 0, 0, 0, 0};
    SetServiceStatus(g_status, &st);
}

static DWORD WINAPI control(DWORD what, DWORD, void *, void *) {
    if (what == SERVICE_CONTROL_STOP) SetEvent(g_stop);
    return NO_ERROR;
}

static PROCESS_INFORMATION run(const wchar_t *role) {
    wchar_t self[MAX_PATH], line[MAX_PATH + 20];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    swprintf(line, MAX_PATH + 20, L"\"%ls\" %ls", self, role);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    CreateProcessW(nullptr, line, nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, nullptr, &si, &pi);
    return pi;
}

static void WINAPI service(DWORD, wchar_t **) {
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_status = RegisterServiceCtrlHandlerExW(kName, control, nullptr);
    PROCESS_INFORMATION pi = run(L"console");
    state(SERVICE_RUNNING);
    WaitForSingleObject(g_stop, 20000);
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    state(SERVICE_STOPPED);
}

// The console program: writes to its console and reads it back.
static int console() {
    AllocConsole();
    HANDLE out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD n = 0;
    WriteConsoleW(out, L"seen?", 5, &n, nullptr);
    wchar_t back[6] = {};
    ReadConsoleOutputCharacterW(out, back, 5, {0, 0}, &n);
    char said[64];
    const int len = sprintf(said, "the console has: %ls", back);
    HANDLE f = CreateFileW(L"C:\\Windows\\Temp\\pntunseen.new", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    WriteFile(f, said, len, &n, nullptr);
    CloseHandle(f);
    MoveFileExW(L"C:\\Windows\\Temp\\pntunseen.new", kSaid, MOVEFILE_REPLACE_EXISTING);
    Sleep(20000);
    return 0;
}

static int consoles() {
    int n = 0;
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
        wchar_t c[64];
        if (IsWindowVisible(w) && GetClassNameW(w, c, 64) && !wcscmp(c, L"ConsoleWindowClass")) ++*reinterpret_cast<int *>(p);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&n));
    return n;
}

// `reads`: also what the program read. Not of the user's one: where Windows runs without a screen, as in this test, CONOUT$ is
// the output of the first program there.
static void look(const char *who, int before, bool reads) {
    char said[64] = {};
    for (int i = 0; i < 150 && !*said; i++, Sleep(100)) {
        HANDLE f = CreateFileW(kSaid, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        DWORD n;
        if (f == INVALID_HANDLE_VALUE) continue;
        ReadFile(f, said, sizeof said - 1, &n, nullptr);
        CloseHandle(f);
    }
    int more = 0;
    for (int i = 0; i < 10 && !more; i++, Sleep(100)) more = consoles() - before;
    printf("%s: %s%swindows of it: %d\n", who, reads ? said : "", reads ? ", " : "", more);
    DeleteFileW(kSaid);
}

int wmain(int argc, wchar_t **argv) {
    if (argc > 1 && !wcscmp(argv[1], L"console")) return FreeConsole(), console();
    if (argc > 1) {
        SERVICE_TABLE_ENTRYW table[] = {{const_cast<wchar_t *>(kName), service}, {}};
        return !StartServiceCtrlDispatcherW(table);
    }
    DeleteFileW(kSaid);
    int before = consoles();
    PROCESS_INFORMATION pi = run(L"console");
    look("the user's", before, false);
    TerminateProcess(pi.hProcess, 0);
    WaitForSingleObject(pi.hProcess, 5000);
    for (int i = 0; i < 50 && consoles() != before; i++) Sleep(100);

    wchar_t self[MAX_PATH], line[MAX_PATH + 20];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    swprintf(line, MAX_PATH + 20, L"\"%ls\" service", self);
    SC_HANDLE m = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    SC_HANDLE s = CreateServiceW(m, kName, kName, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, line,
                                 nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!s) return printf("CreateService: %lu\n", GetLastError());
    before = consoles();
    if (!StartServiceW(s, 0, nullptr)) printf("StartService: %lu\n", GetLastError());
    look("a service's", before, true);
    SERVICE_STATUS st;
    ControlService(s, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 100 && QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED; i++) Sleep(100);
    printf("stopped: %d\n", st.dwCurrentState == SERVICE_STOPPED);
    DeleteService(s);
    CloseServiceHandle(s);
    CloseServiceHandle(m);
}
