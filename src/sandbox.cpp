#include "sandbox.h"
#include <aclapi.h>
#include <ntsecapi.h>
#include <sddl.h>
#include <userenv.h>
#include <algorithm>
#include <cwchar>
#include <mutex>

#ifdef SANDBOX_TEST_HOOKS
DWORD StartProbe();  // unit_test.cpp
void HandleProbe(Op op, Reader& in, Writer& out);
#endif

// The name under which Windows knows the container. It has no capabilities: not even access to the internet.
static const wchar_t kProfile[] = L"StupidPDF.Sandbox";
static const wchar_t kStorageKey[] = L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppContainer\\Storage\\stupidpdf.sandbox";
static const size_t kMemory = size_t(2) << 30;
static const wchar_t* const kRoles[] = {L"pdf", L"ocr", L"probe", L"probeocr"};

static double Now() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / f.QuadPart;
}

static std::wstring ExePath() {
    static wchar_t exe[32768];
    GetModuleFileNameW(nullptr, exe, _countof(exe));
    return exe;
}

static bool InContainer(HANDLE process) {
    HANDLE token;
    DWORD is = 0, n;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
    bool ok = GetTokenInformation(token, TokenIsAppContainer, &is, sizeof is, &n) && is;
    CloseHandle(token);
    return ok;
}

// ---- the window's side ----

// Changes what the container may do with a file, folder or registry key.
static bool SetAccess(std::wstring name, SE_OBJECT_TYPE type, PSID sid, ACCESS_MODE mode, DWORD access, DWORD inheritance) {
    PACL old = nullptr, acl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    EXPLICIT_ACCESSW a{};
    a.grfAccessPermissions = access;
    a.grfAccessMode = mode;
    a.grfInheritance = inheritance;
    a.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    a.Trustee.ptstrName = static_cast<LPWSTR>(sid);
    bool ok = !GetNamedSecurityInfoW(name.c_str(), type, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old, nullptr, &sd) &&
              !SetEntriesInAclW(1, &a, old, &acl) &&
              !SetNamedSecurityInfoW(name.data(), type, DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
    if (acl) LocalFree(acl);
    if (sd) LocalFree(sd);
    return ok;
}

// A folder of the user's own, unlike Program Files, is closed to containers. Opens just our two files, which hold
// nothing secret, and only to our own container.
static bool LetContainerRead(PSID sid) {
    std::wstring exe = ExePath(), dll = exe.substr(0, exe.rfind(L'\\') + 1) + L"pdfium.dll";
    bool ok = true;
    for (auto& file : {exe, dll}) ok = ok && SetAccess(file, SE_FILE_OBJECT, sid, GRANT_ACCESS, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, NO_INHERITANCE);
    return ok;
}

// Whether an entry for the container itself lets it write.
static bool MayWrite(const std::wstring& name, SE_OBJECT_TYPE type, PSID sid, DWORD writing) {
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoW(name.c_str(), type, DACL_SECURITY_INFORMATION, nullptr, nullptr, &acl, nullptr, &sd)) return false;
    bool may = false;
    for (DWORD i = 0; acl && i < acl->AceCount; i++) {
        void* ace;
        if (!GetAce(acl, i, &ace) || static_cast<ACE_HEADER*>(ace)->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
        auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        may |= EqualSid(&allowed->SidStart, sid) && (allowed->Mask & writing);
    }
    LocalFree(sd);
    return may;
}

// Windows gives every container a folder and a registry key to keep things in, which outlive the process. We need
// neither. Deleting the profile still removes them. Not being able to lock them is no reason to refuse to work.
static void LockStorage(PSID sid) {
    static std::mutex one;
    static bool done;
    std::lock_guard lock(one);
    if (done) return;
    LPWSTR text = nullptr;
    PWSTR folder = nullptr;
    if (ConvertSidToStringSidW(sid, &text) && SUCCEEDED(GetAppContainerFolderPath(text, &folder))) {
        const DWORD below = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
        done = GetFileAttributesW(folder) != INVALID_FILE_ATTRIBUTES;  // it exists once the profile does
        if (MayWrite(folder, SE_FILE_OBJECT, sid, FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL))
            done &= SetAccess(folder, SE_FILE_OBJECT, sid, SET_ACCESS, FILE_GENERIC_READ | FILE_GENERIC_EXECUTE, below);
        std::wstring key = std::wstring(L"CURRENT_USER\\") + kStorageKey;
        if (MayWrite(key, SE_REGISTRY_KEY, sid, KEY_SET_VALUE | GENERIC_WRITE | GENERIC_ALL))
            done &= SetAccess(key, SE_REGISTRY_KEY, sid, SET_ACCESS, KEY_READ, below);
    }
    if (folder) CoTaskMemFree(folder);
    if (text) LocalFree(text);
}

// Access for the user and for Windows itself, plus whatever is added.
struct Access {
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES)};
    DWORD error = 0;  // must be looked at: without a descriptor Windows would use its defaults
    explicit Access(const std::wstring& more = {}) {
        HANDLE token = nullptr;
        alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
        DWORD n;
        LPWSTR sid = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) || !GetTokenInformation(token, TokenUser, user, sizeof user, &n) ||
            !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user)->User.Sid, &sid) ||
            !ConvertStringSecurityDescriptorToSecurityDescriptorW((L"D:P(A;;GA;;;SY)(A;;GA;;;" + std::wstring(sid) + L")" + more).c_str(), SDDL_REVISION_1,
                                                                  &attributes.lpSecurityDescriptor, nullptr)) {
            error = GetLastError();
            if (!error) error = ERROR_ACCESS_DENIED;
        }
        if (sid) LocalFree(sid);
        if (token) CloseHandle(token);
    }
    ~Access() { if (attributes.lpSecurityDescriptor) LocalFree(attributes.lpSecurityDescriptor); }
    Access(const Access&) = delete;
    Access& operator=(const Access&) = delete;
};

// The user's desktop lets every container in, so a sandbox that starts elsewhere could still move there. So its token
// goes without what the user gets in by: the id of the session, or being an administrator. Windows can't start a
// program that way, which is why its first thread has the complete one until SandboxMain. Both are in the container.
static HANDLE LesserToken() {
    HANDLE user = nullptr, less = nullptr;
    alignas(TOKEN_GROUPS) BYTE logon[sizeof(TOKEN_GROUPS) + SECURITY_MAX_SID_SIZE], admins[SECURITY_MAX_SID_SIZE];
    DWORD n, size = sizeof admins;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT, &user) &&
        GetTokenInformation(user, TokenLogonSid, logon, sizeof logon, &n) && CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins, &size)) {
        SID_AND_ATTRIBUTES off[] = {{reinterpret_cast<TOKEN_GROUPS*>(logon)->Groups[0].Sid, 0}, {admins, 0}};
        if (!CreateRestrictedToken(user, 0, DWORD(std::size(off)), off, 0, nullptr, 0, nullptr, &less)) less = nullptr;
    }
    DWORD error = GetLastError();
    if (user) CloseHandle(user);
    SetLastError(error);
    return less;
}

// Lets a process open its own token, as text recognition does. That of an administrator would only be open to other
// administrators, which the sandbox isn't any more. Other sandboxes can't get to it, as they can't open the process.
static bool OpenOwnToken(HANDLE process, PSID container) {
    HANDLE token = nullptr;
    LPWSTR sid = nullptr;
    bool ok = false;
    DWORD error = 0;
    if (OpenProcessToken(process, READ_CONTROL | WRITE_DAC, &token) && ConvertSidToStringSidW(container, &sid)) {
        Access access(L"(A;;GA;;;" + std::wstring(sid) + L")");
        ok = !access.error && SetKernelObjectSecurity(token, DACL_SECURITY_INFORMATION, access.attributes.lpSecurityDescriptor);
        error = access.error;
    }
    if (!error) error = GetLastError();
    if (token) CloseHandle(token);
    if (sid) LocalFree(sid);
    SetLastError(error);
    return ok;
}

// The complete one, for a thread that is still suspended. Windows can only make it once there is a process in the container.
static bool LendToken(HANDLE thread, [[maybe_unused]] SECURITY_CAPABILITIES& container) {
    HANDLE user = nullptr, inside = nullptr, lent = nullptr;
    bool ok = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT, &user);
#ifndef SANDBOX_UNCONFINED
    // Not in every version of the import libraries.
    using Create = BOOL(WINAPI*)(HANDLE, PSECURITY_CAPABILITIES, PHANDLE);
    auto create = reinterpret_cast<Create>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CreateAppContainerToken"));
    ok = ok && create && create(user, &container, &inside);
#endif
    ok = ok && DuplicateTokenEx(inside ? inside : user, TOKEN_QUERY | TOKEN_IMPERSONATE, nullptr, SecurityImpersonation, TokenImpersonation, &lent) &&
         SetThreadToken(&thread, lent);
    DWORD error = GetLastError();
    for (HANDLE h : {user, inside, lent})
        if (h) CloseHandle(h);
    SetLastError(error);
    return ok;
}

// A desktop that is never shown, for all sandboxes of this process: on the user's own they could see the screen. It
// stays until this process ends. Its name can't be guessed, as Windows would open one that exists already instead of
// making it. Empty if it can't be made; the next call tries again.
static std::wstring Desktop(PSID container) {
    static std::mutex one;
    static HDESK desktop;
    static std::wstring name;
    std::lock_guard lock(one);
    if (desktop) return name;
    unsigned long long random[2];
    LPWSTR sid = nullptr;
    if (!RtlGenRandom(random, sizeof random) || !ConvertSidToStringSidW(container, &sid)) return {};
    wchar_t rights[16];
    swprintf_s(rights, L"0x%x", READ_CONTROL | DESKTOP_READOBJECTS | DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU | DESKTOP_ENUMERATE | DESKTOP_WRITEOBJECTS);
    Access access(L"(A;;" + std::wstring(rights) + L";;;" + sid + L")S:(ML;;NW;;;LW)");
    LocalFree(sid);
    if (access.error) {
        SetLastError(access.error);
        return {};
    }
    name = L"StupidPDF." + std::to_wstring(random[0]) + L"." + std::to_wstring(random[1]);
    desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, &access.attributes);
    return desktop ? name : std::wstring();
}

static PSID ContainerSid() {
    static PSID sid = [] {
        PSID s = nullptr;
        return SUCCEEDED(DeriveAppContainerSidFromAppContainerName(kProfile, &s)) ? s : nullptr;
    }();
    return sid;
}

static PSID CapabilitySid(const wchar_t* name) {
    PSID *groups = nullptr, *sids = nullptr;
    DWORD g = 0, n = 0;
    // Not in every version of the import libraries.
    using Derive = BOOL(WINAPI*)(LPCWSTR, PSID**, DWORD*, PSID**, DWORD*);
    auto derive = reinterpret_cast<Derive>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "DeriveCapabilitySidsFromName"));
    return derive && derive(name, &groups, &g, &sids, &n) && n ? sids[0] : nullptr;
}

void Sandbox::Start() {
    if (process) return;
    auto fail = [&](DWORD code = GetLastError()) {
        Kill();
        throw Lost{Lost::NOSANDBOX, code};
    };
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    map = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, DWORD(kChannelSize), nullptr);
    request = CreateEventW(&inherit, FALSE, FALSE, nullptr);
    reply = CreateEventW(&inherit, FALSE, FALSE, nullptr);
    job = CreateJobObjectW(nullptr, nullptr);
    if (!map || !request || !reply || !job) fail();
    channel = static_cast<Channel*>(MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, 0));
    if (!channel) fail();

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS |
                                              JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    limits.ProcessMemoryLimit = kMemory;
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui{JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS |
                                       JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                                       JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_WRITECLIPBOARD};
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
        !SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof ui)) fail();

    SECURITY_CAPABILITIES container{ContainerSid()};
    if (!container.AppContainerSid) fail();
    // Text recognition is a part of Windows that doesn't work without these two. The second one also lets it read, but
    // not write, settings of other programs in the registry; there is no way for it to send them anywhere.
    SID_AND_ATTRIBUTES forOcr[2]{};
    if (role == Ocr || role == ProbeOcr) {
        static PSID sids[] = {CapabilitySid(L"lpacCom"), CapabilitySid(L"registryRead")};
        for (int i = 0; i < 2; i++) {
            if (!sids[i]) fail(ERROR_NOT_SUPPORTED);
            forOcr[i] = {sids[i], SE_GROUP_ENABLED};
        }
        container.Capabilities = forOcr;
        container.CapabilityCount = 2;
    }
    HANDLE handles[] = {map, request, reply};
    DWORD noChildren = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED, lessAccess = PROCESS_CREATION_ALL_APPLICATION_PACKAGES_OPT_OUT;
    DWORD64 protections = PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON | PROCESS_CREATION_MITIGATION_POLICY_STRICT_HANDLE_CHECKS_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_FONT_DISABLE_ALWAYS_ON | PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON | PROCESS_CREATION_MITIGATION_POLICY_PROHIBIT_DYNAMIC_CODE_ALWAYS_ON;
    struct Attribute { DWORD_PTR what; void* value; size_t size; };
    std::vector<Attribute> attributes{{PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof handles}, {PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job}};
#ifndef SANDBOX_UNCONFINED  // only defined for fuzzing with AddressSanitizer, which doesn't work in a container
    attributes.push_back({PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &container, sizeof container});
    attributes.push_back({PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, &noChildren, sizeof noChildren});
    attributes.push_back({PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &protections, sizeof protections});
    attributes.push_back({PROC_THREAD_ATTRIBUTE_ALL_APPLICATION_PACKAGES_POLICY, &lessAccess, sizeof lessAccess});
#endif
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, DWORD(attributes.size()), 0, &size);
    std::vector<char> buffer(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
    if (!InitializeProcThreadAttributeList(list, DWORD(attributes.size()), 0, &size)) fail();
    for (auto& a : attributes)
        if (!UpdateProcThreadAttribute(list, 0, a.what, a.value, a.size, nullptr, nullptr)) fail();

    std::wstring exe = ExePath(), command = L"\"" + exe + L"\" --sandbox " + kRoles[role];
    for (HANDLE h : handles) command += L" " + std::to_wstring(reinterpret_cast<unsigned long long>(h));
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_FORCEOFFFEEDBACK;
    si.lpAttributeList = list;
    PROCESS_INFORMATION pi{};
    // The user's environment would tell names and paths. Windows puts the container's own folder in LOCALAPPDATA.
    wchar_t windows[MAX_PATH];
    GetWindowsDirectoryW(windows, MAX_PATH);
    std::wstring environment = std::wstring(L"LOCALAPPDATA=-") + L'\0' + L"SystemRoot=" + windows + L'\0';
    environment += L'\0';
    // Nothing for the container, which is the same for every sandbox: they could open each other otherwise.
    Access own;
    if (own.error) fail(own.error);
    std::wstring desktop = Desktop(container.AppContainerSid);
    if (desktop.empty()) fail();
    si.StartupInfo.lpDesktop = desktop.data();
    LockStorage(container.AppContainerSid);
    HANDLE token = LesserToken();
    if (!token) fail();
    auto create = [&] {
        return CreateProcessAsUserW(token, exe.c_str(), command.data(), &own.attributes, &own.attributes, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | DETACHED_PROCESS | CREATE_UNICODE_ENVIRONMENT,
                                    environment.data(), windows, &si.StartupInfo, &pi);
    };
    bool ok = create();
    DWORD error = ok ? 0 : GetLastError();
    if (error == ERROR_FILE_NOT_FOUND) {  // the first time for this user
        PSID sid = nullptr;
        if (SUCCEEDED(CreateAppContainerProfile(kProfile, L"StupidPDF", L"Reads PDFs without access to anything else", nullptr, 0, &sid))) FreeSid(sid);
        LockStorage(container.AppContainerSid);
        ok = create();
        error = ok ? 0 : GetLastError();
    }
    DeleteProcThreadAttributeList(list);
    CloseHandle(token);
    if (!ok) fail(error);
    process = pi.hProcess;
    id = pi.dwProcessId;
    ok = OpenOwnToken(process, container.AppContainerSid) && LendToken(pi.hThread, container) && ResumeThread(pi.hThread) != DWORD(-1);
    error = ok ? 0 : GetLastError();
    CloseHandle(pi.hThread);
    if (!ok) fail(error);
#ifndef SANDBOX_UNCONFINED
    if (!InContainer(process)) fail(ERROR_ACCESS_DENIED);
#endif
}

void Sandbox::Kill() {
    if (job) TerminateJobObject(job, 1);
    if (channel) UnmapViewOfFile(channel);
    for (HANDLE* h : {&process, &job, &map, &request, &reply}) {
        if (*h) CloseHandle(*h);
        *h = nullptr;
    }
    channel = nullptr;
    ready = false;
}

std::vector<unsigned char> Sandbox::Wait(const Patience& patience, HANDLE wake) {
    double start = Now();
    for (;;) {
        double more = patience(Now() - start);
        if (more < 0) {
            Kill();
            throw Lost{Lost::SLOW};
        }
        HANDLE on[] = {reply, process, wake};
        DWORD r = WaitForMultipleObjects(wake ? 3 : 2, on, FALSE, DWORD((std::min)(more, 60000.0)) + 1);
        if (r == WAIT_OBJECT_0) {
            size_t n = channel->size;  // read once, and copied before anything looks at it: the sandbox can still write here
            if (n > kMaxMessage) break;
            auto* from = reinterpret_cast<const unsigned char*>(channel + 1);
            return {from, from + n};
        }
        if (r == WAIT_OBJECT_0 + 1 || r == WAIT_FAILED) break;
    }
    DWORD code = 0;
    GetExitCodeProcess(process, &code);
    Kill();
    throw Lost{Lost::CRASHED, code};
}

void Sandbox::WaitReady() {
    for (int attempt = 0; !ready; attempt++) {
        Start();
        std::vector<unsigned char> hello;
        try {
            hello = Wait([](double t) { return 20000 - t; }, nullptr);
        } catch (const Lost& l) {
            // A program that can't even start has no access to its own file.
            if (l.why == Lost::CRASHED && !attempt && LetContainerRead(ContainerSid())) continue;
            throw Lost{Lost::NOSANDBOX, l.code};
        }
        Reader in(hello);
        DWORD error = in.Get<DWORD>();
        if (!in.ok) error = ERROR_INVALID_DATA;
        if (!error) { ready = true; return; }
        Kill();
        if (error == ERROR_ACCESS_DENIED && !attempt && LetContainerRead(ContainerSid())) continue;
        throw Lost{error == ERROR_MOD_NOT_FOUND ? Lost::NOENGINE : Lost::NOSANDBOX, error};
    }
}

unsigned long long Sandbox::Give(HANDLE h, DWORD access) {
    WaitReady();
    HANDLE there = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), h, process, &there, access, FALSE, 0)) {
        DWORD code = GetLastError();
        Kill();
        throw Lost{Lost::CRASHED, code};
    }
    return reinterpret_cast<unsigned long long>(there);
}

std::vector<unsigned char> Sandbox::Call(Op op, const Writer& w, const Patience& patience, HANDLE wake) {
    WaitReady();
    if (w.data.size() > kMaxMessage) throw Lost{Lost::CRASHED, ERROR_INVALID_DATA};
    ResetEvent(reply);
    InterlockedExchange(&channel->cancel, 0);
    memcpy(channel + 1, w.data.data(), w.data.size());
    channel->op = DWORD(op);
    channel->size = DWORD(w.data.size());
    SetEvent(request);
    return Wait(patience, wake);
}

void Sandbox::Cancel() {
    if (channel) InterlockedExchange(&channel->cancel, 1);
}

void RemoveSandboxProfile() { DeleteAppContainerProfile(kProfile); }

// ---- inside the sandbox ----

static Channel* g_channel;

// Threads started later would be open to other sandboxes, as they get the default access and not that of the first one.
[[maybe_unused]] static bool CloseToOthers() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, &token)) return false;
    Access own;
    BOOL present = FALSE, defaulted;
    TOKEN_DEFAULT_DACL dacl{};
    bool ok = !own.error && GetSecurityDescriptorDacl(own.attributes.lpSecurityDescriptor, &present, &dacl.DefaultDacl, &defaulted) && present &&
              SetTokenInformation(token, TokenDefaultDacl, &dacl, sizeof dacl);
    CloseHandle(token);
    return ok;
}

bool SandboxCancelled() { return g_channel->cancel != 0; }

int SandboxMain() {
    // Looked at by hand, as CommandLineToArgvW would load the whole shell.
    const wchar_t* line = GetCommandLineW();
    const wchar_t* end = wcschr(*line == L'"' ? line + 1 : line, *line == L'"' ? L'"' : L' ');
    wchar_t name[16];
    unsigned long long numbers[3];
    if (!end || swscanf_s(end + (*end == L'"'), L" --sandbox %15ls %llu %llu %llu", name, unsigned(_countof(name)), &numbers[0], &numbers[1], &numbers[2]) != 4) return -1;
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#ifndef SANDBOX_UNCONFINED
    if (!InContainer(GetCurrentProcess()) || !CloseToOthers()) return 2;
#endif
    // See LendToken.
    if (!RevertToSelf()) return 2;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    HANDLE handles[3];
    for (int i = 0; i < 3; i++) handles[i] = reinterpret_cast<HANDLE>(numbers[i]);
    g_channel = static_cast<Channel*>(MapViewOfFile(handles[0], FILE_MAP_WRITE, 0, 0, 0));
    if (!g_channel) return 3;

    std::wstring role = name;
    Handler handle = nullptr;
    DWORD error = 0;
    if (role == kRoles[Sandbox::Pdf]) {
        handle = HandlePdf;
        error = StartPdf();
    } else if (role == kRoles[Sandbox::Ocr]) {
        handle = HandleOcr;
#ifdef SANDBOX_TEST_HOOKS
    } else if (role == kRoles[Sandbox::Probe] || role == kRoles[Sandbox::ProbeOcr]) {
        handle = HandleProbe;
        error = StartProbe();
#endif
    } else {
        return 4;
    }

    Writer out;
    out.Put(error);
    auto answer = [&] {
        if (out.data.size() > kMaxMessage) ExitProcess(5);
        memcpy(g_channel + 1, out.data.data(), out.data.size());
        g_channel->size = DWORD(out.data.size());
        SetEvent(handles[2]);
    };
    answer();
    while (WaitForSingleObject(handles[1], INFINITE) == WAIT_OBJECT_0) {
        auto* from = reinterpret_cast<const unsigned char*>(g_channel + 1);
        std::vector<unsigned char> data(from, from + (std::min)(size_t(g_channel->size), kMaxMessage));
        Op op = Op(g_channel->op);
        Reader in(data);
        out.data.clear();
        handle(op, in, out);
        answer();
    }
    return 0;
}
