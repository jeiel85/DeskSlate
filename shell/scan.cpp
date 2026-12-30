#include "scan.hpp"

#include <windows.h>
#include <shlwapi.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "texts.hpp"
#include "ui.hpp"

// Defender's command line does the work. Its service, which that asks, starts with the first scan and needs some seconds before
// it answers. Watching files as they are opened is what its driver does, and there is none here: Defender does not know that,
// and says that it protects. So every result says what it is worth, and how old the list of threats is.
//
// It only finds. Asked to remove a threat too, it waits for its driver, minutes long, and then leaves the file where it is.
namespace scan {

namespace {

// RPC_S_SERVER_UNAVAILABLE and EPT_S_NOT_REGISTERED: the service has only just started.
constexpr const wchar_t *kNoAnswer[] = {L"0x800106ba", L"0x800106d9"};
constexpr ULONGLONG kPatience = 90'000;
constexpr wchar_t kList[] = L"====";  // the line above the threats

struct Job {
    std::wstring what;
    std::atomic<bool> stop{false}, done{false};
    DWORD code = 1;
    std::wstring said;     // all that Defender wrote
    std::wstring threats;  // what of that is about threats, for the user
    std::wstring file;     // the first of them
};

std::wstring program() {
    wchar_t path[MAX_PATH] = L"";
    ExpandEnvironmentStringsW(L"%ProgramFiles%\\Windows Defender\\MpCmdRun.exe", path, MAX_PATH);
    return path;
}

bool start_service() {
    SC_HANDLE all = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    SC_HANDLE one = all ? OpenServiceW(all, L"WinDefend", SERVICE_START | SERVICE_QUERY_STATUS) : nullptr;
    const bool there = one && (StartServiceW(one, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING);
    if (one) CloseServiceHandle(one);
    if (all) CloseServiceHandle(all);
    return there;
}

// Runs it to its end, or to `stop`; what it wrote is in `said`.
DWORD ask(const std::wstring &args, std::wstring &said, const std::atomic<bool> *stop) {
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE from = nullptr, to = nullptr;
    if (!CreatePipe(&from, &to, &inherit, 0)) return ERROR_NOT_ENOUGH_MEMORY;
    SetHandleInformation(from, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = to;
    PROCESS_INFORMATION pi{};
    const std::wstring exe = program();
    std::wstring line = L"\"" + exe + L"\" " + args;
    const bool runs = CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    DWORD code = runs ? 1 : GetLastError();
    CloseHandle(to);
    std::string bytes;
    while (runs) {
        DWORD n = 0;
        char part[4096];
        if (stop && *stop) TerminateProcess(pi.hProcess, 1);
        if (!PeekNamedPipe(from, nullptr, 0, nullptr, &n, nullptr)) break;  // it has ended, and all is read
        if (!n) Sleep(50);
        else if (ReadFile(from, part, sizeof part, &n, nullptr)) bytes.append(part, n);
    }
    CloseHandle(from);
    if (runs) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    const int size = static_cast<int>(bytes.size()), n = MultiByteToWideChar(CP_OEMCP, 0, bytes.data(), size, nullptr, 0);
    said.assign(static_cast<size_t>(n), 0);
    MultiByteToWideChar(CP_OEMCP, 0, bytes.data(), size, said.data(), n);
    return code;
}

// The program ends with 2 when there are threats, of which it writes a list, and also when something went wrong. An error of
// Windows, when it did not start at all, can be 2 as well.
bool failed(const Job &job) {
    return job.code && (job.code != 2 || job.said.find(kList) == std::wstring::npos || job.said.find(L"hr = 0x") != std::wstring::npos);
}

std::wstring error_text(DWORD code) {
    wchar_t text[512];
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, text, 512, nullptr);
    return n ? std::wstring(text, n) : std::to_wstring(code);
}

std::wstring args(const std::wstring &what) {
    // "C:\" ends with a backslash, which would take the quote after it for a character.
    return L"-Scan -ScanType 3 -File " + (what.size() == 3 ? what : L"\"" + what + L"\"") + L" -DisableRemediation";
}

// The files that `shown` may stand for. It has "?" for each letter that the code page of the console does not have: in an
// English Windows, for all of a Korean name.
std::vector<std::wstring> meant(const std::wstring &shown) {
    std::vector<std::wstring> all{shown.substr(0, 2)};
    for (size_t at = 3; at < shown.size() && !all.empty();) {
        const size_t end = std::min(shown.find(L'\\', at), shown.size());
        const std::wstring part = shown.substr(at, end - at);
        at = end + 1;
        std::vector<std::wstring> next;
        for (const std::wstring &folder : all) {
            if (part.find(L'?') == std::wstring::npos) {
                next.push_back(folder + L"\\" + part);
                continue;
            }
            WIN32_FIND_DATAW found;
            HANDLE h = FindFirstFileW((folder + L"\\" + part).c_str(), &found);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                const std::wstring name = found.cFileName;
                bool same = name.size() == part.size();
                for (size_t i = 0; same && i < name.size(); i++) same = name[i] > 0x7F || (part[i] != L'?' && towlower(name[i]) == towlower(part[i]));
                if (same) next.push_back(folder + L"\\" + name);
            } while (FindNextFileW(h, &found));
            FindClose(h);
        }
        all = std::move(next);
    }
    std::erase_if(all, [](auto &f) { return !PathFileExistsW(f.c_str()); });
    return all;
}

// A line without the spaces that put the lines below each other. A path keeps its own.
std::wstring tidy(const std::wstring &said) {
    std::wstring line;
    const size_t path = said.find(L":\\");  // after the drive's letter
    for (size_t i = 0; i < said.size(); i++) {
        if (said[i] == L'\r') continue;
        const bool in_path = path != std::wstring::npos && i + 1 >= path;
        if (in_path || said[i] != L' ' || (!line.empty() && line.back() != L' ')) line += said[i];
    }
    return line;
}

// What Defender says about each threat stands below a line of "=", in Windows' language.
void list_threats(Job &job) {
    const std::wstring &said = job.said;
    int lines = 0;
    size_t at = said.find(kList);
    at = at == std::wstring::npos ? said.size() : said.find(L'\n', at);
    while (at < said.size() && lines < 24 && !job.stop) {
        const size_t end = std::min(said.find(L'\n', at + 1), said.size());
        std::wstring line = tidy(said.substr(at + 1, end - at - 1));
        at = end;
        if (line.empty() || line.starts_with(L"--")) continue;
        const size_t colon = line.find(L":\\");
        if (colon != std::wstring::npos && colon) {
            // What is inside of an archive follows after "->".
            const size_t inside = std::min(line.find(L"->", colon), line.size());
            const std::wstring shown = line.substr(colon - 1, inside - colon + 1);
            std::vector<std::wstring> files = meant(shown);
            if (files.size() > 1)  // only those that have a threat
                std::erase_if(files, [&](auto &f) {
                    Job one;
                    if (!job.stop) one.code = ask(args(f), one.said, &job.stop);
                    return one.code != 2 || failed(one);
                });
            std::wstring names;
            for (auto &f : files) names += (names.empty() ? L"" : L"\n") + line.substr(0, colon - 1) + f + line.substr(inside);
            if (!files.empty()) line = names;
            if (!files.empty() && job.file.empty()) job.file = files[0];
        }
        job.threats += line + L"\n";
        lines++;
    }
    if (at < said.size()) job.threats += L"...";
}

bool too_early(const std::wstring &said) {
    for (const wchar_t *code : kNoAnswer) if (said.find(code) != std::wstring::npos) return true;
    return false;
}

void work(Job &job) {
    const ULONGLONG since = GetTickCount64();
    if (!start_service()) {
        job.code = GetLastError();
    } else {
        do job.code = ask(args(job.what), job.said, &job.stop);
        while (too_early(job.said) && !job.stop && GetTickCount64() - since < kPatience && (Sleep(1000), true));
        if (job.code && !failed(job)) list_threats(job);
    }
    job.done = true;
}

HRESULT CALLBACK on_progress(HWND hwnd, UINT msg, WPARAM wp, LPARAM, LONG_PTR data) {
    Job &job = *reinterpret_cast<Job *>(data);
    if (msg == TDN_CREATED) SendMessageW(hwnd, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 0);
    if (msg == TDN_TIMER && job.done) SendMessageW(hwnd, TDM_CLICK_BUTTON, IDCANCEL, 0);
    if (msg == TDN_BUTTON_CLICKED && wp == IDCANCEL && !job.done) job.stop = true;
    return S_OK;
}

// False if the user ended it.
bool scan(ui::Dialogs &dialogs, Job &job) {
    std::thread worker(work, std::ref(job));
    TASKDIALOGCONFIG d{};
    d.dwFlags = TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_CALLBACK_TIMER;
    d.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    d.pszWindowTitle = text_of(Text::Scan);
    d.pszMainInstruction = text_of(Text::ScanRuns);
    d.pszContent = job.what.c_str();
    d.pfCallback = on_progress;
    d.lpCallbackData = reinterpret_cast<LONG_PTR>(&job);
    int button = 0;
    dialogs.show(d, &button);
    worker.join();
    return !job.stop;
}

std::wstring note() {
    FILETIME when{};
    DWORD size = sizeof when;
    SYSTEMTIME t{};
    wchar_t date[80] = L"?";
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Defender\\Signature Updates", L"AVSignatureApplied", RRF_RT_ANY, nullptr, &when,
                     &size) == ERROR_SUCCESS && size == sizeof when && FileTimeToSystemTime(&when, &t))
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_LONGDATE, &t, nullptr, date, 80, nullptr);
    wchar_t text[1100];  // wsprintfW writes 1024 at most
    wsprintfW(text, text_of(Text::ScanNote), date);
    return text;
}

}  // namespace

int run(const wchar_t *what) {
    ui::Dialogs dialogs;
    Job job;
    job.what = what;
    // "C:\" in quotes came as C:"
    if (job.what.ends_with(L'"')) job.what.back() = L'\\';
    if (!scan(dialogs, job)) return 1;

    const bool no = failed(job);
    const std::wstring about = note(), more = no ? (job.said.empty() ? error_text(job.code) : job.said) : job.code ? job.threats + L"\n" + text_of(Text::ScanDelete) : job.what;
    const TASKDIALOG_BUTTON show{100, text_of(Text::ScanShow)};
    TASKDIALOGCONFIG d{};
    d.dwFlags = TDF_SIZE_TO_CONTENT;
    d.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    d.pszWindowTitle = text_of(Text::Scan);
    d.pszMainIcon = job.code ? TD_WARNING_ICON : TD_INFORMATION_ICON;
    d.pszMainInstruction = text_of(no ? Text::ScanFailed : job.code ? Text::ScanFound : Text::ScanClean);
    d.pszContent = more.c_str();
    d.pszFooterIcon = TD_INFORMATION_ICON;
    d.pszFooter = about.c_str();
    d.nDefaultButton = IDCLOSE;
    if (!job.file.empty()) d.pButtons = &show, d.cButtons = 1;
    int button = 0;
    dialogs.show(d, &button);
    if (button == show.nButtonID) ShellExecuteW(nullptr, nullptr, L"explorer.exe", (L"/select,\"" + job.file + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    return static_cast<int>(job.code);
}

}  // namespace scan
