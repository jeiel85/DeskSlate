// What the server of a local port is told when a client goes. By the number of that message a service knows whether it has
// seen all the others, and only then ends what it does for the client.
#include <windows.h>
#include <winternl.h>

#include <cstdio>
#include <cstring>
#include <string>

struct Header { USHORT data, total, type, info; HANDLE pid, tid; ULONG id; ULONGLONG view; };
struct PortAttributes { ULONG flags; SECURITY_QUALITY_OF_SERVICE qos; SIZE_T message, bandwidth, pool, section, view, sections; ULONG dup, reserved; };
struct Attributes { ULONG allocated, valid; };
struct Context { void *port, *message; ULONG sequence, id, callback; };
struct Message { Header h; char text[64]; };

NTSTATUS NTAPI NtAlpcCreatePort(HANDLE*, OBJECT_ATTRIBUTES*, PortAttributes*);
NTSTATUS NTAPI NtAlpcConnectPort(HANDLE*, UNICODE_STRING*, OBJECT_ATTRIBUTES*, PortAttributes*, ULONG, void*, Header*, SIZE_T*, Attributes*, Attributes*, LARGE_INTEGER*);
NTSTATUS NTAPI NtAlpcAcceptConnectPort(HANDLE*, HANDLE, ULONG, OBJECT_ATTRIBUTES*, PortAttributes*, void*, Header*, Attributes*, BOOLEAN);
NTSTATUS NTAPI NtAlpcSendWaitReceivePort(HANDLE, ULONG, Header*, Attributes*, Header*, SIZE_T*, Attributes*, LARGE_INTEGER*);
SIZE_T NTAPI AlpcInitializeMessageAttribute(ULONG, Attributes*, SIZE_T, SIZE_T*);

#define NT(name) reinterpret_cast<decltype(name)*>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), #name)))
constexpr ULONG kSync = 0x20000, kRelease = 0x10000, kContext = 0x20000000;

static wchar_t g_path[] = L"\\RPC Control\\ports of the test";
static UNICODE_STRING g_name{sizeof g_path - 2, sizeof g_path, g_path};
static PortAttributes g_port;

static Message text(const char* what) {
    Message m{};
    m.h.data = static_cast<USHORT>(strlen(what) + 1);
    m.h.total = static_cast<USHORT>(sizeof(Header) + m.h.data);
    strcpy(m.text, what);
    return m;
}

static void ask(HANDLE port, const char* what) {
    Message m = text(what), r;
    SIZE_T size = sizeof r;
    const NTSTATUS s = NT(NtAlpcSendWaitReceivePort)(port, kSync, &m.h, nullptr, &r.h, &size, nullptr, nullptr);
    if (s) printf("asking: %08lx\n", static_cast<unsigned long>(s));
}

static int client(const std::wstring& how) {
    Message m = text("hello");
    HANDLE port;
    if (NTSTATUS s = NT(NtAlpcConnectPort)(&port, &g_name, nullptr, &g_port, kSync, nullptr, &m.h, nullptr, nullptr, nullptr, nullptr))
        return printf("connecting: %08lx\n", static_cast<unsigned long>(s)), 1;
    ask(port, "one");
    ask(port, "two");
    if (how == L"closes") CloseHandle(port), Sleep(500);
    if (how == L"waits") ask(port, "end me");
    return 0;
}

int wmain(int n, wchar_t** v) {
    g_port.flags = 0x10000;
    g_port.qos = {sizeof g_port.qos, SecurityImpersonation, SECURITY_DYNAMIC_TRACKING, FALSE};
    g_port.message = sizeof(Message);
    g_port.bandwidth = g_port.pool = g_port.section = g_port.view = g_port.sections = ~SIZE_T{0} >> 1;
    if (n > 1) return client(v[1]);
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &g_name, 0, nullptr, nullptr);
    HANDLE port;
    if (NTSTATUS s = NT(NtAlpcCreatePort)(&port, &oa, &g_port)) return printf("creating: %08lx\n", static_cast<unsigned long>(s)), 1;
    wchar_t me[MAX_PATH];
    GetModuleFileNameW(nullptr, me, MAX_PATH);
    for (const wchar_t* how : {L"closes", L"ends", L"waits"}) {
        printf("a client that %ls\n", how);
        fflush(stdout);
        std::wstring line = L"\"" + std::wstring(me) + L"\" " + how;
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi;
        if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return 1;
        FILETIME created, x, y, z;
        GetProcessTimes(pi.hProcess, &created, &x, &y, &z);
        HANDLE side = nullptr;
        for (int type = 0; type != 5;) {
            Message m{};
            SIZE_T size = sizeof m, need;
            alignas(8) char room[128];
            auto* at = reinterpret_cast<Attributes*>(room);
            NT(AlpcInitializeMessageAttribute)(kContext, at, sizeof room, &need);
            LARGE_INTEGER wait;
            wait.QuadPart = -100000000;
            const NTSTATUS s = NT(NtAlpcSendWaitReceivePort)(port, 0, nullptr, nullptr, &m.h, &size, at, &wait);
            if (s) { printf("  receiving: %08lx\n", static_cast<unsigned long>(s)); break; }
            type = m.h.type & 0xFF;
            printf("  type %x, %u bytes, from %s", m.h.type, m.h.data, m.h.pid == UlongToHandle(pi.dwProcessId) ? "it" : m.h.pid ? "another" : "no one");
            if (at->valid & kContext) {
                const auto* c = reinterpret_cast<Context*>(at + 1);
                printf(", of %p, number %lu", c->port, c->sequence);
            }
            if (type == 5) printf(", %s", m.h.data == 8 && !memcmp(m.text, &created, 8) ? "with the time it was created" : "without the time");
            printf("\n");
            if (type == 10) {
                NT(NtAlpcAcceptConnectPort)(&side, port, 0, nullptr, &g_port, reinterpret_cast<void*>(0x1234), &m.h, nullptr, TRUE);
            } else if (type == 1 && !strcmp(m.text, "end me")) {
                TerminateProcess(pi.hProcess, 0);
            } else if (type == 1) {
                Message a = text("yes");
                a.h.id = m.h.id;
                NT(NtAlpcSendWaitReceivePort)(port, kRelease, &a.h, nullptr, nullptr, nullptr, nullptr, nullptr);
            }
        }
        if (side) CloseHandle(side);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
}
