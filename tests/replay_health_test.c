// Real bounded log reader/parser against a temporary file and fake NVIDIA
// preferences. Never reads the user's NVIDIA log/settings or changes recording.
#include "replay_health.h"
#include <assert.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static LSTATUS WINAPI FakeRegGetValueW(HKEY, LPCWSTR, LPCWSTR, DWORD, DWORD *, void *, DWORD *);
static HRESULT WINAPI FakeSHGetKnownFolderPath(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR *);
static HANDLE WINAPI FakeCreateFileW(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static void WINAPI FakeGetSystemTimeAsFileTime(LPFILETIME);
#define RegGetValueW FakeRegGetValueW
#define SHGetKnownFolderPath FakeSHGetKnownFolderPath
#define CreateFileW FakeCreateFileW
#define GetSystemTimeAsFileTime FakeGetSystemTimeAsFileTime
#include "../src/replay_health.c"
#undef RegGetValueW
#undef SHGetKnownFolderPath
#undef CreateFileW
#undef GetSystemTimeAsFileTime

static wchar_t fixture[MAX_PATH];
static uint64_t wallBase;
static struct
{
    uint64_t now;
    DWORD preference, desktop, dvrDesktop;
    BOOL missingLog, missingSetting, shortSetting;
} env;

static LSTATUS WINAPI FakeRegGetValueW(HKEY key, LPCWSTR subkey, LPCWSTR value,
    DWORD flags, DWORD *type, void *data, DWORD *size)
{
    assert(key == HKEY_CURRENT_USER && type == NULL && flags == RRF_RT_DWORD);
    assert(wcscmp(subkey, L"SOFTWARE\\NVIDIA Corporation\\Global\\ShadowPlay\\NVSPCAPS") == 0);
    assert(*size == sizeof(DWORD));
    if (env.missingSetting) return ERROR_FILE_NOT_FOUND;
    if (wcscmp(value, L"IsShadowPlayEnabledUser") == 0) *(DWORD *)data = env.preference;
    else if (wcscmp(value, L"DwmEnabledUser") == 0) *(DWORD *)data = env.desktop;
    else { assert(wcscmp(value, L"DwmDvrEnabledV1") == 0); *(DWORD *)data = env.dvrDesktop; }
    if (env.shortSetting) *size = 1;
    return ERROR_SUCCESS;
}

static HRESULT WINAPI FakeSHGetKnownFolderPath(REFKNOWNFOLDERID folder, DWORD flags, HANDLE token, PWSTR *out)
{
    assert(IsEqualGUID(folder, &FOLDERID_LocalAppData) && !flags && !token);
    const wchar_t path[] = L"C:\\TestUser";
    *out = CoTaskMemAlloc(sizeof(path));
    assert(*out);
    memcpy(*out, path, sizeof(path));
    return S_OK;
}

static HANDLE WINAPI FakeCreateFileW(LPCWSTR path, DWORD access, DWORD share,
    LPSECURITY_ATTRIBUTES security, DWORD disposition, DWORD flags, HANDLE template)
{
    assert(wcscmp(path, L"C:\\TestUser\\NVIDIA Corporation\\NVIDIA Overlay\\console.log") == 0);
    assert(access == GENERIC_READ && share == (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE));
    assert(!security && disposition == OPEN_EXISTING && !template);
    assert(flags == (FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN));
    if (env.missingLog) return INVALID_HANDLE_VALUE;
    return CreateFileW(fixture, access, share, security, disposition, flags, template);
}

static void WINAPI FakeGetSystemTimeAsFileTime(LPFILETIME out)
{
    const uint64_t ticks = (wallBase + env.now) * 10000;
    out->dwHighDateTime = (DWORD)(ticks >> 32);
    out->dwLowDateTime = (DWORD)ticks;
}

static void WriteBytes(const char *bytes, size_t size, BOOL truncate)
{
    HANDLE file = CreateFileW(fixture, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, truncate ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(file != INVALID_HANDLE_VALUE);
    DWORD written = 0;
    assert(WriteFile(file, bytes, (DWORD)size, &written, NULL) && written == size);
    CloseHandle(file);
}

static void Append(const char *bytes) { WriteBytes(bytes, strlen(bytes), FALSE); }

static void EntryAt(const char *message, const char *service, uint64_t time)
{
    const uint64_t ticks = (wallBase + time) * 10000;
    const FILETIME ft = {(DWORD)ticks, (DWORD)(ticks >> 32)};
    SYSTEMTIME utc, local;
    assert(FileTimeToSystemTime(&ft, &utc) && SystemTimeToTzSpecificLocalTime(NULL, &utc, &local));
    char line[2048];
    const int count = snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u.%03u INFO  %s  %s\r\n",
        local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond,
        local.wMilliseconds, service, message);
    assert(count > 0 && (size_t)count < sizeof(line));
    Append(line);
}

static void Entry(const char *message) { EntryAt(message, "ShadowPlayService", env.now); }
static void Rejected(void) { Entry("Attempted to save and instant replay while instant replay was disabled"); }
static void Running(BOOL running)
{
    Entry("GetInstantReplayRunningStatus returns:  {");
    Append(running ? "\t\"status\": true,\n" : "\t\"status\": false,\n");
    Append("\t\"_return_code\": 0,\n\t\"_return_status\": \"Success\",\n\t\"_return_internal\": 0\n} \r\n");
}

static ReplayHealth Reset(BOOL baseline)
{
    memset(&env, 0, sizeof(env));
    env.now = 100000;
    env.preference = env.desktop = env.dvrDesktop = 1;
    WriteBytes("", 0, TRUE);
    ReplayHealth state = {0};
    if (baseline) assert(!PollReplayHealth(&state, TRUE, env.now));
    return state;
}

static BOOL Poll(ReplayHealth *state, uint64_t advance)
{
    env.now += advance;
    return PollReplayHealth(state, TRUE, env.now);
}

static void TestSustainedFailureAndRecovery(void)
{
    ReplayHealth state = Reset(TRUE);
    Rejected();
    assert(!Poll(&state, 0));
    assert(state.reason == REPLAY_HEALTH_SAVE_REJECTED);
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS - 1));
    assert(Poll(&state, 1));
    Running(TRUE);
    assert(!Poll(&state, 0) && !state.suspect);

    state = Reset(TRUE);
    EntryAt("IR Enabled: true Running: false", "IntantReplay", env.now);
    assert(!Poll(&state, 0));
    assert(Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
    assert(state.reason == REPLAY_HEALTH_NOT_RECORDING);
    Entry("IR Started");
    assert(!Poll(&state, 0));

    state = Reset(TRUE);
    Running(FALSE);
    assert(!Poll(&state, 0));
    assert(Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
    Entry("IR Disabled");
    assert(!Poll(&state, 0));
    Entry("IR Enabled");
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
}

static void TestHistoricalAndMalformedEntries(void)
{
    ReplayHealth state = Reset(FALSE);
    Rejected(); // Before monitoring: never replay a historical incident.
    assert(!Poll(&state, 0));
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
    EntryAt("IR Enabled: true Running: false", "IntantReplay", env.now - REPLAY_HEALTH_FRESH_MS - 1);
    EntryAt("IR Enabled: true Running: false", "IntantReplay", env.now + 1000);
    EntryAt("IR Enabled: true Running: false", "GalleryService", env.now);
    Append("GetInstantReplayRunningStatus returns:  {\n\"status\":false,\"_return_code\":0}\n");
    assert(!Poll(&state, 0) && !state.suspect);
    Entry("GetInstantReplayRunningStatus returns:  {");
    Append("\"status\":false,\"_return_code\":-1}\n");
    assert(!Poll(&state, 0) && !state.suspect);
    Entry("GetInstantReplayRunningStatus returns:  {");
    Append("\"status\":\"false\",\"_return_code\":0}\n");
    assert(!Poll(&state, 0) && !state.suspect);
    Entry("GetInstantReplayRunningStatus returns:  {");
    Append("\"status\":false,\"_return_code\":0\n");
    Entry("IR Started"); // An interleaved log header cancels incomplete JSON.
    Append("}\n");
    assert(!Poll(&state, 0) && state.recording);
    Rejected();
    assert(!Poll(&state, 0));
    assert(!Poll(&state, REPLAY_HEALTH_FRESH_MS + 1)); // Missing evidence is unknown.
    Rejected();
    assert(!Poll(&state, 0));
    env.now += REPLAY_HEALTH_FRESH_MS + 1;
    Rejected();
    assert(!Poll(&state, 0)); // A fresh message after a gap starts a new timer.
    assert(Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
}

static void TestPartialAndOversizedReads(void)
{
    ReplayHealth state = Reset(TRUE);
    Entry("GetInstantReplayRunningStatus returns:  {");
    Append("\t\"stat");
    assert(!Poll(&state, 0) && !state.suspect);
    Append("us\": false,\n\t\"_return_code\": 0\n}");
    assert(!Poll(&state, 0) && !state.suspect);
    Append("\n");
    assert(!Poll(&state, 0) && state.suspect);
    assert(Poll(&state, REPLAY_HEALTH_CONFIRM_MS));

    char noise[HEALTH_READ_LIMIT + 1];
    memset(noise, 'x', sizeof(noise));
    WriteBytes(noise, 1500, FALSE);
    Append("\n");
    assert(!Poll(&state, 0) && !state.suspect);
    Rejected();
    assert(!Poll(&state, 0) && state.suspect);
    WriteBytes(noise, sizeof(noise), FALSE);
    Rejected();
    assert(!Poll(&state, 0) && !state.suspect); // Bounded backlog skip.
    Rejected();
    assert(!Poll(&state, 0) && state.suspect);

    state = Reset(FALSE);
    Append("partial old log");
    assert(!Poll(&state, 0));
    Rejected(); // Baseline was in the middle of a line; discard its continuation.
    assert(!Poll(&state, 0) && !state.suspect);
    Rejected();
    assert(!Poll(&state, 0) && state.suspect);
}

static void TestPolicyAndFileChanges(void)
{
    for (unsigned option = 0; option < 5; ++option)
    {
        ReplayHealth state = Reset(TRUE);
        Rejected();
        if (option == 0) env.desktop = 0;
        if (option == 1) env.dvrDesktop = 0;
        if (option == 2) env.preference = 0;
        if (option == 3) env.missingSetting = TRUE;
        if (option == 4) env.shortSetting = TRUE;
        assert(!Poll(&state, 0) && !state.suspect && !state.hasCursor);
    }
    ReplayHealth state = Reset(TRUE);
    Rejected();
    assert(!Poll(&state, 0));
    assert(!PollReplayHealth(&state, FALSE, env.now)); // Pause/remote/replay OFF.
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
    Rejected();
    assert(!Poll(&state, 0));
    env.missingLog = TRUE;
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
    env.missingLog = FALSE;
    assert(!Poll(&state, 0));
    Rejected();
    assert(!Poll(&state, 0));
    WriteBytes("", 0, TRUE); // In-place truncation invalidates old evidence.
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS));

    Rejected();
    assert(!Poll(&state, 0));
    HANDLE old = CreateFileW(fixture, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(old != INVALID_HANDLE_VALUE && DeleteFileW(fixture));
    WriteBytes("", 0, TRUE);
    Rejected(); // Same path, new file identity: baseline rather than old failure.
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
    CloseHandle(old);
}

static void TestNoRestartLoop(void)
{
    ReplayHealth state = Reset(TRUE);
    Rejected();
    assert(!Poll(&state, 0));
    assert(Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
    ReplayHealthRepairAttempted(&state, env.now);
    assert(!Poll(&state, 0));
    Rejected();
    assert(!Poll(&state, 0));
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
    env.now += REPLAY_HEALTH_COOLDOWN_MS;
    Rejected();
    assert(!Poll(&state, 0));
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS)); // Cooldown alone is insufficient.
    Running(TRUE);
    assert(!Poll(&state, 0));
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS) && !state.blockedUntilHealthy);
    Rejected();
    assert(!Poll(&state, 0));
    assert(Poll(&state, REPLAY_HEALTH_CONFIRM_MS));

    ReplayHealthRepairAttempted(&state, env.now);
    assert(!Poll(&state, 0));
    Running(TRUE);
    assert(!Poll(&state, 0));
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS));
    Rejected();
    assert(!Poll(&state, 0));
    assert(!Poll(&state, REPLAY_HEALTH_CONFIRM_MS)); // Recovered, but cooldown remains.
}

int main(void)
{
    wchar_t temp[MAX_PATH];
    assert(GetTempPathW(_countof(temp), temp));
    assert(GetTempFileNameW(temp, L"ash", 0, fixture));
    SYSTEMTIME date = {.wYear = 2026, .wMonth = 9, .wDay = 12, .wHour = 12};
    FILETIME ft;
    assert(SystemTimeToFileTime(&date, &ft));
    wallBase = FileTimeMs(ft);
    TestSustainedFailureAndRecovery();
    TestHistoricalAndMalformedEntries();
    TestPartialAndOversizedReads();
    TestPolicyAndFileChanges();
    TestNoRestartLoop();
    assert(DeleteFileW(fixture));
    puts("Replay health tests passed (log parsing, freshness, policy, rotation, partial reads, cooldown).");
    return 0;
}
