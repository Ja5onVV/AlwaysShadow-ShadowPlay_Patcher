// NVIDIA's replay ON flag and the configured buffer duration do not prove that
// recording is running. Observe its own capture/save diagnostics instead.
#include "replay_health.h"
#include "cJSON.h"
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define HEALTH_READ_LIMIT 65536u

static void ClearEvidence(ReplayHealth *state)
{
    state->suspect = state->recording = FALSE;
    state->reason = REPLAY_HEALTH_NONE;
}

static void ResetStream(ReplayHealth *state)
{
    state->hasCursor = state->dropLine = FALSE;
    state->lineUsed = state->jsonUsed = 0;
    ClearEvidence(state);
}

void ReplayHealthRepairAttempted(ReplayHealth *state, uint64_t now)
{
    ResetStream(state);
    state->blockedUntilHealthy = TRUE;
    state->cooldownUntil = now + REPLAY_HEALTH_COOLDOWN_MS;
}

static BOOL DesktopCaptureExpected(void)
{
    // Both the user's desktop preference and DVR desktop capture must be ON.
    // With desktop capture off, enabled-but-idle replay is normal outside games.
    const wchar_t *values[] = {L"IsShadowPlayEnabledUser", L"DwmEnabledUser", L"DwmDvrEnabledV1"};
    for (size_t i = 0; i < _countof(values); ++i)
    {
        DWORD value = 0, size = sizeof(value);
        if (RegGetValueW(HKEY_CURRENT_USER,
                L"SOFTWARE\\NVIDIA Corporation\\Global\\ShadowPlay\\NVSPCAPS", values[i],
                RRF_RT_DWORD, NULL, &value, &size) != ERROR_SUCCESS ||
            size != sizeof(value) || value != 1)
            return FALSE;
    }
    return TRUE;
}

static uint64_t FileTimeMs(FILETIME time)
{
    return (((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime) / 10000;
}

static BOOL FreshTimestamp(const char *line, uint64_t wallNow, uint64_t *stamp)
{
    SYSTEMTIME local = {0}, utc;
    FILETIME time;
    int end = 0;
    if (strlen(line) < 24 || sscanf(line, "%4hu-%2hu-%2hu %2hu:%2hu:%2hu.%3hu%n",
            &local.wYear, &local.wMonth, &local.wDay, &local.wHour,
            &local.wMinute, &local.wSecond, &local.wMilliseconds, &end) != 7 ||
        end != 23 || line[23] != ' ' ||
        !TzSpecificLocalTimeToSystemTime(NULL, &local, &utc) || !SystemTimeToFileTime(&utc, &time))
        return FALSE;
    *stamp = FileTimeMs(time);
    return *stamp <= wallNow && wallNow - *stamp <= REPLAY_HEALTH_FRESH_MS;
}

static void RecordingObserved(ReplayHealth *state, uint64_t now)
{
    state->suspect = FALSE;
    state->reason = REPLAY_HEALTH_NONE;
    if (!state->recording) state->recordingSince = now;
    state->recording = TRUE;
    state->lastEvidenceAt = now;
}

static void FailureObserved(ReplayHealth *state, ReplayHealthReason reason, uint64_t now)
{
    state->recording = FALSE;
    if (!state->suspect) state->suspectSince = now;
    state->suspect = TRUE;
    if (reason > state->reason) state->reason = reason;
    state->lastEvidenceAt = now;
}

static void ConsumeLine(ReplayHealth *state, char *line, uint64_t now, uint64_t wallNow)
{
    size_t length = strlen(line);
    while (length && (line[length - 1] == ' ' || line[length - 1] == '\r')) line[--length] = '\0';
    uint64_t stamp = 0;
    if (length >= 24 && line[4] == '-' && line[7] == '-')
    {
        state->jsonUsed = 0; // A new entry invalidates any incomplete response.
        if (!FreshTimestamp(line, wallNow, &stamp)) return;
        const char *message = line + 24;
        const char service[] = "INFO  ShadowPlayService  ";
        const char panel[] = "INFO  IntantReplay  "; // NVIDIA's spelling.
        if (strncmp(message, service, sizeof(service) - 1) == 0)
        {
            message += sizeof(service) - 1;
            if (strcmp(message, "Attempted to save and instant replay while instant replay was disabled") == 0)
                FailureObserved(state, REPLAY_HEALTH_SAVE_REJECTED, now);
            else if (strcmp(message, "IR Started") == 0 || strcmp(message, "IR Saved") == 0)
                RecordingObserved(state, now);
            else if (strcmp(message, "IR Available") == 0)
                FailureObserved(state, REPLAY_HEALTH_NOT_RECORDING, now);
            else if (strcmp(message, "IR Disabled") == 0 || strcmp(message, "IR Enabled") == 0)
                ClearEvidence(state); // Deliberate toggles/initialization are not failures.
            else if (strcmp(message, "GetInstantReplayRunningStatus returns:  {") == 0)
            {
                state->json[0] = '{';
                state->jsonUsed = 1;
                state->jsonTime = stamp;
            }
        }
        else if (strncmp(message, panel, sizeof(panel) - 1) == 0)
        {
            message += sizeof(panel) - 1;
            if (strcmp(message, "IR Enabled: true Running: false") == 0)
                FailureObserved(state, REPLAY_HEALTH_NOT_RECORDING, now);
            else if (strcmp(message, "IR Enabled: true Running: true") == 0)
                RecordingObserved(state, now);
            else if (strncmp(message, "IR Enabled: false Running: ", 26) == 0)
                ClearEvidence(state);
        }
        return;
    }

    if (!state->jsonUsed) return;
    if (state->jsonUsed + length + 1 >= sizeof(state->json))
    {
        state->jsonUsed = 0;
        ClearEvidence(state);
        return;
    }
    memcpy(state->json + state->jsonUsed, line, length);
    state->jsonUsed += length;
    state->json[state->jsonUsed] = '\0';
    if (!strchr(line, '}')) return;
    cJSON *response = cJSON_ParseWithOpts(state->json, NULL, TRUE);
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(response, "status");
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(response, "_return_code");
    if (state->jsonTime <= wallNow && wallNow - state->jsonTime <= REPLAY_HEALTH_FRESH_MS &&
        cJSON_IsBool(status) && cJSON_IsNumber(code) && code->valuedouble == 0)
    {
        if (cJSON_IsTrue(status)) RecordingObserved(state, now);
        else FailureObserved(state, REPLAY_HEALTH_NOT_RECORDING, now);
    }
    else ClearEvidence(state);
    cJSON_Delete(response);
    state->jsonUsed = 0;
}

static void ConsumeBytes(ReplayHealth *state, const char *data, size_t length, uint64_t now, uint64_t wallNow)
{
    for (size_t i = 0; i < length; ++i)
    {
        if (data[i] == '\n')
        {
            if (!state->dropLine)
            {
                state->line[state->lineUsed] = '\0';
                ConsumeLine(state, state->line, now, wallNow);
            }
            state->lineUsed = 0;
            state->dropLine = FALSE;
        }
        else if (!state->dropLine)
        {
            if (!data[i] || state->lineUsed + 1 >= sizeof(state->line))
            {
                state->dropLine = TRUE;
                state->jsonUsed = 0;
                ClearEvidence(state);
            }
            else state->line[state->lineUsed++] = data[i];
        }
    }
}

static BOOL ReadNewLogEntries(ReplayHealth *state, uint64_t now)
{
    wchar_t path[32768];
    PWSTR appData = NULL;
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, 0, NULL, &appData))) return FALSE;
    const int written = swprintf_s(path, _countof(path), L"%ls\\NVIDIA Corporation\\NVIDIA Overlay\\console.log", appData);
    CoTaskMemFree(appData);
    if (written < 0) return FALSE;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    BOOL success = FALSE;
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(file, &info)) goto cleanup;
    const uint64_t size = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
    if (!state->hasCursor || state->volume != info.dwVolumeSerialNumber ||
        state->indexHigh != info.nFileIndexHigh || state->indexLow != info.nFileIndexLow ||
        size < state->offset || size - state->offset > HEALTH_READ_LIMIT)
    {
        // Start/resume/rotation/backlog: establish a baseline at EOF. Old errors
        // and partial log entries must never reset a newly healthy overlay.
        ResetStream(state);
        state->hasCursor = TRUE;
        state->volume = info.dwVolumeSerialNumber;
        state->indexHigh = info.nFileIndexHigh;
        state->indexLow = info.nFileIndexLow;
        state->offset = size;
        if (size)
        {
            LARGE_INTEGER last = {.QuadPart = (LONGLONG)(size - 1)};
            char byte;
            DWORD count;
            if (!SetFilePointerEx(file, last, NULL, FILE_BEGIN) ||
                !ReadFile(file, &byte, 1, &count, NULL) || count != 1) goto cleanup;
            state->dropLine = byte != '\n';
        }
    }
    LARGE_INTEGER position = {.QuadPart = (LONGLONG)state->offset};
    if (!SetFilePointerEx(file, position, NULL, FILE_BEGIN)) goto cleanup;
    FILETIME wallTime;
    GetSystemTimeAsFileTime(&wallTime);
    char buffer[4096];
    while (state->offset < size)
    {
        const DWORD wanted = (DWORD)(size - state->offset < sizeof(buffer) ? size - state->offset : sizeof(buffer));
        DWORD count = 0;
        if (!ReadFile(file, buffer, wanted, &count, NULL) || !count) goto cleanup;
        ConsumeBytes(state, buffer, count, now, FileTimeMs(wallTime));
        state->offset += count;
    }
    success = TRUE;
cleanup:
    CloseHandle(file);
    return success;
}

BOOL PollReplayHealth(ReplayHealth *state, BOOL eligible, uint64_t now)
{
    // A fresh message after a long unobserved interval starts a new incident;
    // it must not inherit an already-expired confirmation timer.
    if ((state->suspect || state->recording) && now - state->lastEvidenceAt > REPLAY_HEALTH_FRESH_MS)
        ClearEvidence(state);
    if (!eligible || !DesktopCaptureExpected() || !ReadNewLogEntries(state, now))
    {
        ResetStream(state);
        return FALSE;
    }
    if (state->recording && now - state->recordingSince >= REPLAY_HEALTH_CONFIRM_MS)
        state->blockedUntilHealthy = FALSE;
    return state->suspect && !state->blockedUntilHealthy && now >= state->cooldownUntil &&
        now - state->suspectSince >= REPLAY_HEALTH_CONFIRM_MS;
}
