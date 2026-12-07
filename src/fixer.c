// AlwaysShadow - a program for forcing Shadowplay's Instant Replay to stay on.
// Copyright (C) 2024 Aviv Edery.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#include "defines.h"
#include "Resource.h"
#include "recovery.h"
#include "session.h"
#include "physical_input.h"
#include "patcher.h"
#include "protection_policy.h"
#include "nvidia_overlay.h"
#include "replay_health.h"
#include "ui.h"
#include "cJSON.h"      // For parsing the file with the port and secret for Shadowplay's local server.
#include <tchar.h>      // For dealing with unicode and ANSI strings.
#include <pthread.h>    // For multithreading.
#include <unistd.h>     // For sleep.
#include <wbemidl.h>    // For getting the command line of running processes.
#include <oleauto.h>    // For working with BSTRs.
#include <regex.h>      // For parsing the whitelist.
#include <curl/curl.h>  // For sending requests to Shadowplay's local server which toggles recording on and off.

#define _WIN32_DCOM // This came with the whitelisting function which I dare not touch.

// Replay toggles retain their own backoff; detect new patch targets promptly.
#define POLLING_FREQUENCY_SEC 2

typedef enum
{
    PROCFIELD_NAME,
    PROCFIELD_CMDLINE,
    PROCFIELD_NUMOF,
} ProcessField;

typedef struct
{
    BSTR checkValue;
    ProcessField checkField;
    char isSubstring;
    char isExclusive;
} WhitelistEntry;

typedef struct
{
    size_t ninputs;
    INPUT *inputs;

    size_t nwhitelist;
    WhitelistEntry *whitelist;
    char isExclusiveExists;

    struct curl_slist *headers;
    CURL *curl;

    char comInitialized;
    IWbemLocator *wbemLocator;
    IWbemServices *wbemServices;
    BOOL overlayRepairPending;
    BOOL repairFromHealth;
    BOOL overlayEnableAttempted;
    BOOL overlayAlert;
    ReplayHealth replayHealth;
} FixerCb;

static void Panic(LPTSTR msg);
static void Warn(LPTSTR msg);
static void ReleaseResources(char freeWmi);
static void LoadResources(char loadWmi);
static void ReloadReplayControls();
static ReplayState GetInstantReplayState();
static BOOL IsPhysicalDesktopAvailable(void);
static BOOL CanRepairNvidiaOverlay(void);
static BOOL CanEnableNvidiaOverlay(void);
static void SetOverlayAlert(BOOL alert);
static void PollReplayRecovery(ReplayRecovery *recovery, BOOL refresh, BOOL sessionChanged);

static INPUT *FetchToggleShortcut(size_t *ninputs);
static void CreateInput(INPUT *input, WORD vkey, char isDown);
static char CanToggleInstantReplay(ReplayState currentState);
static void ToggleInstantReplay(ReplayState currentState);
static void ToggleInstantReplayByKeyboardShortcut(ReplayState currentState);

static void ReleaseCurlResources();
static char FetchServerInfo(CURL **handleOut, struct curl_slist **headersOut);
static char SetInstantReplayByPostRequest(char state);

static void InitializeWmi();
static WhitelistEntry *FetchWhitelist(LPTSTR filename, size_t *nwhitelist);
static char IsExclusiveExists(WhitelistEntry *whitelist, size_t nwhitelist);
static void PollRunningProcesses(WhitelistEntry *whitelist, size_t nwhitelist, char *isWhitelistedRunning, char *isExclusiveRunning);
static wchar_t *StripLeadingTrailingWhitespaceWide(wchar_t *str);
static char IsWhitelistMatch(BSTR *fields, WhitelistEntry *entry);

// Not just any str rep will do, it needs to be the name that Win32_Process knows the field by.
static const wchar_t* procfield_str[] = {
    [PROCFIELD_NAME]        L"Name",
    [PROCFIELD_CMDLINE]     L"CommandLine",
};

static FixerCb cb = {0};

// TODO: See about detecting that in-game overlay is off and notifying the user to turn it on.
// TODO: See about detecting apps that are running but suspended (maybe instead detect apps that currently have no window or no foregrounded window?).
// TODO: Apparently the Shadowplay server has TONS of functions, we could use it to get the settings, maybe finally check if in-game overlay is off?
//       They're all in C:\Program Files (x86)\NVIDIA Corporation\NvNode\NvShadowPlayAPI.js
// TODO: Change the tray icon to grayed out when disabled?
// TODO: Improve DPI awareness: https://github.com/Verpous/AlwaysShadow/pull/29

void *FixerLoop(void *arg)
{
    ReplayRecovery recovery = {0};
    LoadResources(TRUE);
    BOOL firstPoll = TRUE;
    for (;;)
    {
        WaitForSingleObject(glbl.wakeEvent, firstPoll ? 0 : POLLING_FREQUENCY_SEC * 1000);
        firstPoll = FALSE;

        pthread_mutex_lock(&glbl.lock);
        char isRefresh = glbl.isRefresh;
        char sessionChanged = glbl.sessionChanged;
        char stopping = glbl.isStopping;
        glbl.isRefresh = FALSE;
        glbl.sessionChanged = FALSE;
        pthread_mutex_unlock(&glbl.lock);
        if (stopping) break;

        PollReplayRecovery(&recovery, isRefresh, sessionChanged);
    }

    PatcherShutdown();
    ReleaseResources(TRUE);
    return NULL;
}

static BOOL IsPhysicalDesktopAvailable(void)
{
    if (!IsLocalInteractiveSession())
    {
        PhysicalInputRequireConfirmation();
        return FALSE;
    }
    return PhysicalInputIsConfirmed();
}

static BOOL CanRepairNvidiaOverlay(void)
{
    pthread_mutex_lock(&glbl.lock);
    BOOL allowed = glbl.rdpOverlayRecoveryEnabled && !glbl.isDisabled &&
        !glbl.sessionChanged && !glbl.isStopping;
    pthread_mutex_unlock(&glbl.lock);
    if (!allowed || !IsPhysicalDesktopAvailable()) return FALSE;

    // Loading the native API can take time; rules may have changed since the
    // normal worker poll. Check again before resetting the capture backend.
    char whitelisted = FALSE, exclusive = FALSE;
    PollRunningProcesses(cb.whitelist, cb.nwhitelist, &whitelisted, &exclusive);
    pthread_mutex_lock(&glbl.lock);
    allowed = glbl.rdpOverlayRecoveryEnabled && !glbl.isDisabled &&
        !glbl.sessionChanged && !glbl.isStopping;
    pthread_mutex_unlock(&glbl.lock);
    if (!allowed || whitelisted || (cb.isExclusiveExists && !exclusive) || !IsPhysicalDesktopAvailable())
        return FALSE;
    // A slow native API load must not restart an overlay that has recovered in
    // the meantime. RDP/explicit repairs retain their original event semantics.
    return !cb.repairFromHealth || PollReplayHealth(&cb.replayHealth,
        GetInstantReplayState() == REPLAY_ON, GetTickCount64());
}

static BOOL CanEnableNvidiaOverlay(void)
{
    pthread_mutex_lock(&glbl.lock);
    BOOL allowed = !glbl.isDisabled && !glbl.sessionChanged && !glbl.isStopping;
    pthread_mutex_unlock(&glbl.lock);
    if (!allowed || !IsPhysicalDesktopAvailable()) return FALSE;

    char whitelisted = FALSE, exclusive = FALSE;
    PollRunningProcesses(cb.whitelist, cb.nwhitelist, &whitelisted, &exclusive);
    pthread_mutex_lock(&glbl.lock);
    allowed = !glbl.isDisabled && !glbl.sessionChanged && !glbl.isStopping;
    pthread_mutex_unlock(&glbl.lock);
    return allowed && !whitelisted && (!cb.isExclusiveExists || exclusive) && IsPhysicalDesktopAvailable();
}

static void SetOverlayAlert(BOOL alert)
{
    if (cb.overlayAlert == alert) return;
    cb.overlayAlert = alert;
    pthread_mutex_lock(&glbl.lock);
    glbl.overlayAlert = alert != FALSE;
    HWND window = glbl.notifyWindow;
    pthread_mutex_unlock(&glbl.lock);
    if (window) PostMessageW(window, TRAY_ICON_SYNC, 0, 0);
}

// One worker iteration, also exercised with fake Win32/NVIDIA boundaries in tests.
static void PollReplayRecovery(ReplayRecovery *recovery, BOOL refresh, BOOL sessionChanged)
{
    pthread_mutex_lock(&glbl.lock);
    const BOOL overlayRecoveryEnabled = glbl.rdpOverlayRecoveryEnabled;
    const BOOL repairRequested = glbl.rdpRecoveryRequested;
    glbl.rdpRecoveryRequested = FALSE;
    pthread_mutex_unlock(&glbl.lock);
    // WTS notifications latch even a connect/disconnect between polls. The
    // protocol query also covers starting in RDP or missing WTS notifications.
    // Lock/unlock, display changes and reloads alone never schedule a reset.
    cb.overlayRepairPending = overlayRecoveryEnabled &&
        (cb.overlayRepairPending || repairRequested || IsRemoteSession());

    if (refresh)
    {
        LOG("Received refresh signal. Refreshing.");
        cb.overlayEnableAttempted = FALSE;
        ReleaseResources(FALSE);
        LoadResources(FALSE);
    }

    const BOOL desktopAvailable = IsPhysicalDesktopAvailable();
    if (!desktopAvailable) cb.overlayEnableAttempted = FALSE;
    if (desktopAvailable != recovery->desktopAvailable)
        LOG("Physical desktop %s.", desktopAvailable ? "confirmed; waiting for NVIDIA to settle" :
            "unavailable; waiting for local hardware input, with replay commands paused");
    RecoveryAction action = UpdateRecovery(recovery, GetTickCount64(), desktopAvailable, sessionChanged);
    if (action == RECOVERY_RELOAD)
    {
        LOG("Physical desktop ready. Reloading NVIDIA controls and resuming Instant Replay checks.");
        ReloadReplayControls();
    }

    pthread_mutex_lock(&glbl.lock);
    BOOL isDisabled = glbl.isDisabled;
    pthread_mutex_unlock(&glbl.lock);
    char isWhitelistedRunning = FALSE, isExclusiveRunning = FALSE;
    if (!isDisabled && action != RECOVERY_WAIT)
        PollRunningProcesses(cb.whitelist, cb.nwhitelist, &isWhitelistedRunning, &isExclusiveRunning);

    pthread_mutex_lock(&glbl.lock);
    isDisabled = glbl.isDisabled;
    const BOOL patchingEnabled = glbl.patchingEnabled;
    const BOOL policyChanged = glbl.sessionChanged || glbl.isStopping;
    pthread_mutex_unlock(&glbl.lock);

    const BOOL repairDesktopReady = action != RECOVERY_WAIT && !policyChanged && IsPhysicalDesktopAvailable();
    const BOOL repairAllowed = GetProtectionPolicy(isDisabled, repairDesktopReady,
        isWhitelistedRunning, cb.isExclusiveExists, isExclusiveRunning) == PATCH_ALLOWED;
    ReplayState replayState = REPLAY_UNKNOWN;
    if (!isDisabled && !isWhitelistedRunning && action != RECOVERY_WAIT && !policyChanged)
        replayState = GetInstantReplayState();
    const BOOL healthRepair = PollReplayHealth(&cb.replayHealth,
        overlayRecoveryEnabled && repairAllowed && replayState == REPLAY_ON && !recovery->awaitingDisable,
        GetTickCount64());
    if ((cb.overlayRepairPending || healthRepair) && repairAllowed)
    {
        cb.repairFromHealth = !cb.overlayRepairPending && healthRepair;
        const char *reason = !cb.repairFromHealth ? "RDP / explicit request" :
            cb.replayHealth.reason == REPLAY_HEALTH_SAVE_REJECTED ? "save rejected while replay is ON" :
            "replay is ON but not recording";
        PatcherTick(patchingEnabled, PATCH_WAITING_FOR_DESKTOP, refresh);
        HRESULT error = S_OK;
        const OverlayRepairResult result = RepairNvidiaOverlay(CanRepairNvidiaOverlay, &error);
        cb.repairFromHealth = FALSE;
        if (result == OVERLAY_REPAIR_CANCELLED) return; // Keep pending until rules permit it.
        cb.overlayRepairPending = FALSE;
        ReplayHealthRepairAttempted(&cb.replayHealth, GetTickCount64());
        if (result == OVERLAY_REPAIR_DISABLED)
            LOG("Replay repair (%s) skipped: NVIDIA overlay is disabled; preserving the user's setting.", reason);
        else if (result == OVERLAY_REPAIR_UNAVAILABLE)
            LOG_WARN("Replay repair (%s) unavailable (HRESULT %#lx). No overlay reset was performed; toggle the repair option to retry.", reason, (unsigned long)error);
        else
        {
            if (result == OVERLAY_REPAIR_OK)
                LOG("Replay repair (%s): NVIDIA overlay cycled off/on. Waiting for NVIDIA to settle before reloading replay controls.", reason);
            else
                LOG_WARN("Replay repair (%s) failed (result %d, HRESULT %#lx); %s.", reason, result, (unsigned long)error,
                    result == OVERLAY_REPAIR_RESTORE_FAILED ? "could not restore the overlay" : "overlay re-enabled after an incomplete reset");

            // Forget the expected ON -> OFF transition and stale controls. The
            // existing settling/physical-input gates handle reconnects during
            // the cycle and NVIDIA initialization before resuming replay.
            UpdateRecovery(recovery, GetTickCount64(), false, false);
            if (result == OVERLAY_REPAIR_RESTORE_FAILED)
            {
                cb.overlayEnableAttempted = TRUE;
                SetOverlayAlert(TRUE);
                PhysicalInputRequireConfirmation();
                WARN(NULL, UiText(
                    L"NVIDIA overlay could not be re-enabled after replay repair.\nPlease turn NVIDIA overlay on in NVIDIA App, then use the physical keyboard or mouse to resume recovery.",
                    L"即时重放修复后未能重新开启 NVIDIA 信息浮窗。\n请在 NVIDIA App 中手动开启信息浮窗，再操作本机键盘或鼠标以恢复即时重放。"));
            }
        }
        return;
    }

    if (isDisabled)
    {
        cb.overlayEnableAttempted = FALSE;
        SetOverlayAlert(FALSE);
    }

    if (!isDisabled && !isWhitelistedRunning && action != RECOVERY_WAIT && !policyChanged)
    {
        const OverlayState overlayState = QueryNvidiaOverlayState();
        if (overlayState == OVERLAY_STATE_ENABLED)
        {
            cb.overlayEnableAttempted = FALSE;
            SetOverlayAlert(FALSE);
        }
        else if (overlayState == OVERLAY_STATE_DISABLED)
        {
            const BOOL wantCapture = !cb.isExclusiveExists || isExclusiveRunning;
            if (!wantCapture)
            {
                SetOverlayAlert(FALSE);
            }
            else if (repairDesktopReady)
            {
                PatcherTick(patchingEnabled, PATCH_WAITING_FOR_DESKTOP, refresh);
                recovery->trackingStableReplay = false;
                if (!cb.overlayEnableAttempted)
                {
                    HRESULT error = S_OK;
                    const OverlayEnableResult result = EnableNvidiaOverlay(CanEnableNvidiaOverlay, &error);
                    if (result == OVERLAY_ENABLE_CANCELLED) return;
                    cb.overlayEnableAttempted = TRUE;
                    if (result == OVERLAY_ENABLE_OK)
                    {
                        LOG("NVIDIA overlay was disabled and has been enabled automatically. Waiting for NVIDIA to settle before resuming Instant Replay.");
                        SetOverlayAlert(FALSE);
                        UpdateRecovery(recovery, GetTickCount64(), false, false);
                    }
                    else
                    {
                        LOG_WARN("Failed to enable NVIDIA overlay automatically (result %d, HRESULT %#lx). Pausing Instant Replay shortcuts until the overlay is enabled.",
                            result, (unsigned long)error);
                        SetOverlayAlert(TRUE);
                    }
                }
                else if (!cb.overlayAlert)
                {
                    LOG_WARN("NVIDIA overlay is still disabled after automatic enable attempt. Pausing Instant Replay shortcuts until the overlay is enabled.");
                    SetOverlayAlert(TRUE);
                }
                return;
            }
            else
            {
                PatcherTick(patchingEnabled, PATCH_WAITING_FOR_DESKTOP, refresh);
                recovery->trackingStableReplay = false;
                return;
            }
        }
    }

    if (isDisabled || isWhitelistedRunning)
        recovery->trackingStableReplay = false;
    else if (action != RECOVERY_WAIT && !policyChanged)
    {
        if (ObserveReplayState(recovery, GetTickCount64(), replayState))
        {
            LOG("Instant Replay stopped unexpectedly or could not start. Suspending recovery and patches until fresh input from the physical PC.");
            PhysicalInputRequireConfirmation();
            action = UpdateRecovery(recovery, GetTickCount64(), false, false);
        }
    }

    // Restore patches in the same poll that detects unavailable capture. A
    // display notification, settings reload or remote disconnect cannot release
    // the physical-input gate. Recheck it after potentially slow WMI queries.
    const BOOL desktopReady = action != RECOVERY_WAIT && !policyChanged && IsPhysicalDesktopAvailable();
    const PatcherPolicy policy = GetProtectionPolicy(isDisabled, desktopReady,
        isWhitelistedRunning, cb.isExclusiveExists, isExclusiveRunning);
    PatcherTick(patchingEnabled, policy, refresh);

    if (isDisabled || isWhitelistedRunning || !desktopReady || replayState == REPLAY_UNKNOWN) return;
    if ((replayState == REPLAY_OFF && (!cb.isExclusiveExists || isExclusiveRunning)) ||
        (replayState == REPLAY_ON && cb.isExclusiveExists && !isExclusiveRunning))
    {
        if (!IsRecoveryAttemptDue(recovery, GetTickCount64())) return;
        if (action != RECOVERY_RELOAD) ReloadReplayControls();
        LOG("Should toggle because: replayState %d, isExclusiveExists %d, isExclusiveRunning %d", replayState, cb.isExclusiveExists, isExclusiveRunning);
        RecordRecoveryAttempt(recovery, GetTickCount64(), replayState == REPLAY_OFF);
        ToggleInstantReplay(replayState);
    }
}

static void Panic(LPTSTR msg)
{
    PatcherShutdown();
    ReleaseResources(TRUE);

    pthread_mutex_lock(&glbl.lock);
    _tcscpy_s(glbl.errorMsg, _countof(glbl.errorMsg), msg);
    glbl.fixerDied = TRUE;
    pthread_mutex_unlock(&glbl.lock);
    pthread_exit(NULL);
}

static void Warn(LPTSTR msg)
{
    for (;;)
    {
        pthread_mutex_lock(&glbl.lock);
        if (glbl.isStopping) {
            pthread_mutex_unlock(&glbl.lock);
            return;
        }

        // If previous warning hasn't been displayed yet, release lock and try again later.
        if (glbl.issueWarning)
        {
            pthread_mutex_unlock(&glbl.lock);
            sleep(1);
            continue;
        }

        _tcscpy_s(glbl.warningMsg, _countof(glbl.warningMsg), msg);
        glbl.issueWarning = TRUE;
        pthread_mutex_unlock(&glbl.lock);
        break;
    }
}

static void ReleaseCurlResources()
{
    // These are safe to call with NULL.
    curl_slist_free_all(cb.headers);
    curl_easy_cleanup(cb.curl);
    
    cb.headers = NULL;
    cb.curl = NULL;
}

static void ReleaseResources(char freeWmi)
{
    // Called by the worker on reload and cooperative shutdown.
    if (freeWmi)
    {
        if (cb.wbemServices != NULL) cb.wbemServices->lpVtbl->Release(cb.wbemServices);
        if (cb.wbemLocator != NULL) cb.wbemLocator->lpVtbl->Release(cb.wbemLocator);
        if (cb.comInitialized) CoUninitialize();

        cb.wbemServices = NULL;
        cb.wbemLocator = NULL;
        cb.comInitialized = FALSE;
    }

    ReleaseCurlResources();

    for (size_t i = 0; i < cb.nwhitelist; i++) SysFreeString(cb.whitelist[i].checkValue);
    free(cb.whitelist);
    free(cb.inputs);

    cb.whitelist = NULL;
    cb.inputs = NULL;
    cb.nwhitelist = 0;
    cb.ninputs = 0;
}

static void LoadResources(char loadWmi)
{
    if (loadWmi) InitializeWmi();
    ReloadReplayControls();
    cb.whitelist = FetchWhitelist(TEXT("Whitelist.txt"), &cb.nwhitelist);
    cb.isExclusiveExists = IsExclusiveExists(cb.whitelist, cb.nwhitelist);

    // Nvidia app no longer supports the server we used to use to control Shadowplay. The code can stay for old GeForce Experience users,
    // but we must verify the shortcut method will work, and some users have complained it doesn't due to lack of having a shortcut.
    if (cb.curl == NULL && cb.ninputs == 0)
    {
        WARN(NULL, TEXT("You appear to have no configured shortcut for toggling Instant Replay. AlwaysShadow will not work without it!\n")
            TEXT("Please configure a shortcut in the NVIDIA overlay (I recommend Ctrl+Shift+F10)"));
    }
}

static void ReloadReplayControls()
{
    size_t ninputs = 0;
    INPUT *inputs = FetchToggleShortcut(&ninputs);
    free(cb.inputs);
    cb.inputs = inputs;
    cb.ninputs = ninputs;
    ReleaseCurlResources();
    FetchServerInfo(&cb.curl, &cb.headers);
}

#pragma region Checking-Active

static ReplayState GetInstantReplayState()
{
    // There's a registry key which will tell us if it's on.
    DWORD isActive = 0;
    DWORD bufsz = sizeof(isActive);
    LSTATUS ret = RegGetValue(HKEY_CURRENT_USER, TEXT("SOFTWARE\\NVIDIA Corporation\\Global\\ShadowPlay\\NVSPCAPS"),
        TEXT("{1B1D3DAA-601D-49E5-8508-81736CA28C6D}"), RRF_RT_DWORD, NULL, (PVOID)&isActive, &bufsz);

    if (ret != ERROR_SUCCESS || bufsz != sizeof(isActive))
    {
        LOG_WARN("Failed to read Instant Replay state: registry status %#lx, value size %lu.", ret, bufsz);
        // An unavailable registry value is not evidence that replay is on or off.
        // In particular, never send a blind toggle while NVIDIA is restarting.
        return REPLAY_UNKNOWN;
    }

    return isActive ? REPLAY_ON : REPLAY_OFF;
}

#pragma endregion // Checking-Active

#pragma region Toggling-Active

static const char *cJSON_GetErrorPtrSafe()
{
    const char *error = cJSON_GetErrorPtr();
    return error == NULL ? "N/A" : error;
}

// Big thanks to PolicyPuma 4 for this function: https://github.com/Verpous/AlwaysShadow/issues/1#issuecomment-1474938711.
static char FetchServerInfo(CURL **handleOut, struct curl_slist **headersOut)
{
    HANDLE mapHandle = OpenFileMapping(FILE_MAP_READ, FALSE, TEXT("{8BA1E16C-FC54-4595-9782-E370A5FBE8DA}"));
    LPVOID mapView = NULL;
    cJSON *infoJson = NULL;
    CURL *handle = NULL;
    struct curl_slist *headers = NULL;
    char success = TRUE;

    *handleOut = NULL;
    *headersOut = NULL;

    if (mapHandle == NULL)
    {
        LOG_WARN("Failed to open the file with the port and secret, error: %s", GetLastErrorStaticStr());
        goto error;
    }

    mapView = MapViewOfFile(mapHandle, FILE_MAP_READ, 0, 0, 0);

    if (mapView == NULL)
    {
        LOG_WARN("Failed to map view of the file with the port and secret, error: %s", GetLastErrorStaticStr());
        goto error;
    }

    infoJson = cJSON_Parse((char *)mapView);

    if (infoJson == NULL)
    {
        LOG_WARN("Failed to parse JSON with error: %s", cJSON_GetErrorPtrSafe());
        goto error;
    }
    
    cJSON *portJson = cJSON_GetObjectItem(infoJson, "port");
    cJSON *secretJson = cJSON_GetObjectItem(infoJson, "secret");

    if (portJson == NULL || secretJson == NULL)
    {
        LOG_WARN("Failed to get port and/or secret from the JSON. port = %p, secret = %p", portJson, secretJson);
        goto error;
    }
    
    if (!cJSON_IsNumber(portJson) || !cJSON_IsString(secretJson))
    {
        LOG_WARN("One of port or secret has the wrong type. port type = %#x (should be %#x), secret type = %#x (should be %#x)",
            portJson->type, cJSON_Number, secretJson->type, cJSON_String);
        goto error;
    }

    int port = portJson->valueint;
    char *secret = secretJson->valuestring;
    LOG("Shadowplay server port: %d, secret: '%s'", port, secret);

    handle = curl_easy_init();

    if (handle == NULL)
    {
        LOG_WARN("Failed to init curl handle");
        goto error;
    }

    HANDLE_CURL_ERROR(error, curl_easy_setopt(handle, CURLOPT_TIMEOUT, 5), "set CURLOPT_TIMEOUT");

    char buf[256];
    sprintf(buf, "http://localhost:%d/ShadowPlay/v.1.0/InstantReplay/Enable", port);
    HANDLE_CURL_ERROR(error, curl_easy_setopt(handle, CURLOPT_URL, buf), "set CURLOPT_URL");

    sprintf(buf, "X_LOCAL_SECURITY_COOKIE: %s", secret);
    headers = curl_slist_append(NULL, buf);
    HANDLE_CURL_ERROR(error, curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers), "set CURLOPT_HTTPHEADER");

    *headersOut = headers;
    *handleOut = handle;
    goto cleanup;

error:
    success = FALSE;
    curl_slist_free_all(headers);
    curl_easy_cleanup(handle);
cleanup:
    if (mapHandle != NULL) CloseHandle(mapHandle);
    if (mapView != NULL) UnmapViewOfFile(mapView);
    cJSON_Delete(infoJson);
    return success;
}

static char SetInstantReplayByPostRequest(char state)
{
    if (cb.curl == NULL && !FetchServerInfo(&cb.curl, &cb.headers))
    {
        LOG_WARN("Failed to set state: %d because the handle info couldn't be fetched", state);
        return FALSE;
    }

    char buf[256];
    sprintf(buf, "{\"status\": %s}", state ? "true" : "false");
    curl_easy_setopt(cb.curl, CURLOPT_POSTFIELDS, buf);
    CURLcode res = curl_easy_perform(cb.curl);

    if (res != CURLE_OK)
    {
        LOG_WARN("Failed to set state: %d due to POST error: %s", state, curl_easy_strerror(res));
        ReleaseCurlResources();
        return FALSE;
    }

    long http_code;
    curl_easy_getinfo(cb.curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (http_code != 200) {
        LOG_WARN("Failed to set state: %d with HTTP status code: %ld", state, http_code);
        ReleaseCurlResources();
        return FALSE;
    }

    return TRUE;
}

static INPUT *FetchToggleShortcut(size_t *ninputs)
{
    INPUT *shortcut;

    DWORD hkeyCount;
    DWORD bufsz = sizeof(hkeyCount);
    LSTATUS ret = RegGetValue(HKEY_CURRENT_USER, TEXT("SOFTWARE\\NVIDIA Corporation\\Global\\ShadowPlay\\NVSPCAPS"),
        TEXT("IRToggleHKeyCount"), RRF_RT_ANY, NULL, (PVOID)&hkeyCount, &bufsz);

    // Defaulting to Alt+Shift+F10.
    if (ret != ERROR_SUCCESS)
    {
        LOG_WARN("Resorting to default toggle shortcut.");

        *ninputs = 6;
        size_t halfinputs = (*ninputs) / 2;
        shortcut = calloc(*ninputs, sizeof(INPUT));
        
        CreateInput(shortcut + 0, VK_MENU, TRUE);
        CreateInput(shortcut + 1, VK_SHIFT, TRUE);
        CreateInput(shortcut + 2, VK_F10, TRUE);

        CreateInput(shortcut + halfinputs + 0, VK_MENU, FALSE);
        CreateInput(shortcut + halfinputs + 1, VK_SHIFT, FALSE);
        CreateInput(shortcut + halfinputs + 2, VK_F10, FALSE);
    }
    else // Reading from registry.
    {
        LOG("Shortcut length: %ld", hkeyCount);

        *ninputs = hkeyCount * 2;
        size_t halfinputs = (*ninputs) / 2;
        shortcut = calloc(*ninputs, sizeof(INPUT));

        // Reading each character of the shortcut from its own registry entry.
        for (int i = 0; i < halfinputs; i++)
        {
            // Creating string of registry name (Should be IRToggleHKey0, IRToggleHKey1, etc.).
            TCHAR valueName[1 << 8];
            if (_sntprintf_s(valueName, _countof(valueName), _TRUNCATE, TEXT("IRToggleHKey%d"), i) == -1)
            {
                LOG_ERROR("Error fitting registry key %d in this buffer!", i);
                PANIC(TEXT("Failed to prepare for reading the toggle shortcut. Quitting."));
            }

            // Reading the registry entry.
            DWORD vkey;
            bufsz = sizeof(vkey);
            ret = RegGetValue(HKEY_CURRENT_USER, TEXT("SOFTWARE\\NVIDIA Corporation\\Global\\ShadowPlay\\NVSPCAPS"), valueName, RRF_RT_ANY, NULL, (PVOID)&vkey, &bufsz);

            if (ret != ERROR_SUCCESS)
            {
                LOG_WARN("Failed to read hotkey %d with error code %#lx. Will retry when NVIDIA is ready.", i, ret);
                free(shortcut);
                *ninputs = 0;
                return NULL;
            }

            LOG("Adding vkey %#lx to shortcut.", vkey);
            CreateInput(shortcut + i, (WORD)vkey, TRUE);
            CreateInput(shortcut + halfinputs + i, (WORD)vkey, FALSE);
        }
    }

    return shortcut;
}

static void CreateInput(INPUT *input, WORD vkey, char isDown)
{
    input->type = INPUT_KEYBOARD;
    input->ki.wVk = vkey;
    input->ki.dwFlags = isDown ? 0 : KEYEVENTF_KEYUP;
}

static char CanToggleInstantReplay(ReplayState currentState)
{
    if (currentState == REPLAY_UNKNOWN) return FALSE;

    pthread_mutex_lock(&glbl.lock);
    char allowed = !glbl.isDisabled && !glbl.sessionChanged && !glbl.isStopping;
    pthread_mutex_unlock(&glbl.lock);

    // Recheck immediately before a command: the desktop or NVIDIA state can change
    // while querying processes, reloading controls or waiting for an HTTP response.
    return allowed && IsPhysicalDesktopAvailable() && GetInstantReplayState() == currentState;
}

static void ToggleInstantReplayByKeyboardShortcut(ReplayState currentState)
{
    if (cb.ninputs == 0 || !CanToggleInstantReplay(currentState)) return;

    LOG("Toggling by keyboard shortcut.");
    UINT sent = SendInput((UINT)cb.ninputs, cb.inputs, sizeof(INPUT));
    if (sent != cb.ninputs)
    {
        LOG_WARN("Only sent %u of %u shortcut inputs: %s. Will retry.", sent, (unsigned)cb.ninputs, GetLastErrorStaticStr());
    }
}

static void ToggleInstantReplay(ReplayState currentState)
{
    if (!CanToggleInstantReplay(currentState)) return;

    // The CURL method is preferable because the keyboard shortcut might have inadvertent side effects,
    // like cycling the user's keyboard language (the default shortcut Alt+Shift+F10 has Alt+Shift in it).
    // Originally we kept the keyboard method as a fallback, but in the new Nvidia app the curl method no longer works at all, so the keyboard method is very important to keep.
    if (!SetInstantReplayByPostRequest(!currentState))
    {
        ToggleInstantReplayByKeyboardShortcut(currentState);
    }
}

# pragma endregion // Toggling-Active

# pragma region Whitelisting

static void InitializeWmi()
{
    const TCHAR *error = TEXT("Failed to initialize WMI: ") T_TCS_FMT TEXT(" returned %d. Quitting.");
    HRESULT res;

    // Initializate the Windows security.
    if (FAILED(res = CoInitializeEx(0, COINIT_MULTITHREADED)))
    {
        LOG_ERROR("CoInitializeEx failed with res %ld.", res);
        PANIC(error, TEXT("CoInitializeEx"), res);
    }

    cb.comInitialized = TRUE;

    if (FAILED(res = CoInitializeSecurity(NULL, -1, NULL, NULL, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE, NULL)))
    {
        LOG_ERROR("CoInitializeSecurity failed with res %ld.", res);
        PANIC(error, TEXT("CoInitializeSecurity"), res);
    }

    if (FAILED(res = CoCreateInstance(&CLSID_WbemLocator, 0, CLSCTX_INPROC_SERVER, &IID_IWbemLocator, (LPVOID *)&cb.wbemLocator)))
    {
        LOG_ERROR("CoCreateInstance failed with res %ld.", res);
        PANIC(error, TEXT("CoCreateInstance"), res);
    }

    if (FAILED(res = cb.wbemLocator->lpVtbl->ConnectServer(cb.wbemLocator, L"ROOT\\CIMV2", NULL, NULL, NULL, 0, NULL, NULL, &cb.wbemServices)))
    {
        LOG_ERROR("ConnectServer failed with res %ld.", res);
        PANIC(error, TEXT("ConnectServer"), res);
    }
}

// fmt must end with a %s where the error string goes.
#define LOG_REGERROR(errcode, compiled, fmt, ...)                                   \
    do {                                                                            \
        char bufLogRegerror[MSG_LEN];                                               \
        regerror((errcode), (compiled), bufLogRegerror, sizeof(bufLogRegerror));    \
        LOG_WARN(fmt, ##__VA_ARGS__, bufLogRegerror);                               \
    } while (FALSE)

static WhitelistEntry *FetchWhitelist(LPTSTR filename, size_t *nwhitelist)
{
    FILE *file = NULL;
    WhitelistEntry *whitelist = NULL;
    // Have to initialize these to *something* that isn't REG_OK.
    int emptylineCompRes = REG_BADPAT;
    int modlineCompRes = REG_BADPAT;
    int normlineCompRes = REG_BADPAT;
    int res;
    *nwhitelist = 0;

    if ((res = _tfopen_s(&file, filename, TEXT("r"))) != 0)
    {
        LOG_WARN("Couldn't open whitelist with error: %s.", strerror(res));
        if (res != ENOENT) WARN(NULL, TEXT("Failed to open whitelist: ") T_TCS_FMT TEXT(". Fix the problem then refresh."), _tcserror(res));
        file = NULL; // Just to be sure.
        goto error;
    }

    regex_t emptylineRegex;
    regex_t modlineRegex;
    regex_t normlineRegex;
    emptylineCompRes = regcomp(&emptylineRegex, "^\\s*$", REG_EXTENDED | REG_NOSUB);
    modlineCompRes = regcomp(&modlineRegex, "^\\s*\\?\\?(\\S*)\\s*((\\s*\\S*)*)\\s*$", REG_EXTENDED);
    normlineCompRes = regcomp(&normlineRegex, "^\\s*(\\S+(\\s*\\S+)*)\\s*$", REG_EXTENDED);

    if (emptylineCompRes != REG_OK || modlineCompRes != REG_OK || normlineCompRes != REG_OK)
    {
        LOG_REGERROR(emptylineCompRes, &emptylineRegex, "emptylineRegex compilation result: %s.");
        LOG_REGERROR(modlineCompRes, &modlineRegex, "modlineRegex compilation result: %s.");
        LOG_REGERROR(normlineCompRes, &normlineRegex, "normlineRegex compilation result: %s.");
        WARN(NULL, TEXT("Failed to load whitelist due to an internal problem. You can retry by hitting refresh."));
        goto error;
    }

    char buffer[1 << 13];
    wchar_t wbuffer[_countof(buffer)];
    int linenum = 0;

    // Iterate over the file line by line.
    while (fgets(buffer, sizeof(buffer), file) != NULL)
    {
        linenum++;

        // fgets writes a newline to the buffer and this is the easiest way I was able to shake it off.
        for (int i = strlen(buffer) - 1; i >= 0 && (buffer[i] == '\n' || buffer[i] == '\r'); i--) buffer[i] = '\0';
        LOG("Checking whitelist line: %d line length: %lld contents: '%s'.", linenum, strlen(buffer), buffer);

        // Check for empty lines, skip them.
        res = regexec(&emptylineRegex, buffer, 0, NULL, 0);

        if (res == REG_OK)
        {
            LOG("Skipping line %d because it is empty.", linenum);
            continue;
        }

        if (res != REG_NOMATCH)
        {
            LOG_REGERROR(res, &emptylineRegex, "Line %d emptylineRegex exec result: %s.", linenum);
            WARN(NULL, TEXT("Failed to load the whitelist due to an internal problem at line: %d. You can retry by hitting refresh."), linenum);
            goto error;
        }

        // We'll write the entry to this variable then create a dynamically allocated copy.
        // The reason is so if we get an error in the middle we don't have to worry about freeing that allocation.
        WhitelistEntry entry = {0};
        entry.checkField = PROCFIELD_CMDLINE;

        // Plenty of array size just to be safe.
        regmatch_t matches[16];
        regmatch_t *commandMatch = NULL;
        res = regexec(&modlineRegex, buffer, _countof(matches), matches, 0);

        if (res == REG_OK)
        {
            regmatch_t *flagsMatch = &matches[1];
            commandMatch = &matches[2];

            if (flagsMatch->rm_so == flagsMatch->rm_eo)
            {
                LOG_WARN("Line %d in the whitelist starts with ?? but has no flags.", linenum);
                WARN(NULL, TEXT("Invalid whitelist line: %d - line starts with ?? but has no flags. Fix the problem then refresh."), linenum);
                goto error;
            }

            char isComment = FALSE;

            for (char *c = &buffer[flagsMatch->rm_so]; c != &buffer[flagsMatch->rm_eo]; c++)
            {
                switch (*c)
                {
                    case 'S':
                        entry.isSubstring = TRUE;
                        break;
                    case 'E':
                        entry.isExclusive = TRUE;
                        break;
                    case 'N':
                        entry.checkField = PROCFIELD_NAME;
                        break;
                    case 'I':
                        // Keep iterating over flag characters even if this is a comment.
                        isComment = TRUE;
                        break;
                    default:
                        LOG_WARN("Invalid flag character: %c in line: %d.", *c, linenum);
                        WARN(NULL, TEXT("Invalid whitelist line: %d - flag character: '%c' is unrecognized. Fix the problem then refresh."), linenum, *c);
                        goto error;
                }
            }

            // If this is a comment line, skip it.
            if (isComment)
            {
                LOG("Skipping line %d because it is a comment.", linenum);
                continue;
            }

            if (commandMatch->rm_so == commandMatch->rm_eo)
            {
                LOG_WARN("Line %d in the whitelist has flags but no command.", linenum);
                WARN(NULL, TEXT("Invalid whitelist line: %d - command is missing. Fix the problem then refresh."), linenum);
                goto error;
            }
        }
        else if (res != REG_NOMATCH)
        {
            LOG_REGERROR(res, &modlineRegex, "Line %d modlineRegex exec result: %s.", linenum);
            WARN(NULL, TEXT("Failed to load the whitelist due to an internal problem at line: %d. You can retry by hitting refresh."), linenum);
            goto error;
        }
        else // res == REG_NOMATCH. We'll try normlineRegex.
        {
            res = regexec(&normlineRegex, buffer, _countof(matches), matches, 0);
            commandMatch = &matches[1];

            if (res != REG_OK)
            {
                LOG_REGERROR(res, &modlineRegex, "Line %d normlineRegex exec result: %s.", linenum);
                WARN(NULL, TEXT("Failed to load the whitelist due to an internal problem at line: %d. You can retry by hitting refresh."), linenum);
                goto error;
            }
        }

        // Converting command to wchar.
        if ((res = mbstowcs_s(NULL, wbuffer, _countof(wbuffer), &buffer[commandMatch->rm_so], commandMatch->rm_eo - commandMatch->rm_so)) != 0)
        {
            LOG_WARN("Received error '%s' when trying to convert line %d command %.*s.",
                strerror(res), linenum, commandMatch->rm_eo - commandMatch->rm_so, &buffer[commandMatch->rm_so]);
            WARN(NULL, TEXT("Failed to load the whitelist due to a problem at line: %d. It may contain unsupported characters. Fix the problem then refresh."), linenum);
            goto error;
        }

        entry.checkValue = SysAllocString(wbuffer);

        // Allocate new whitelist entry.
        whitelist = realloc(whitelist, ((*nwhitelist) + 1) * sizeof(*whitelist));
        whitelist[*nwhitelist] = entry;
        (*nwhitelist)++;

        LOG("Added to the whitelist: line: %d, isSubstring: %d, isExclusive: %d, field: %ls, value length: %lld value: '%ls'.",
            linenum, entry.isSubstring, entry.isExclusive, procfield_str[entry.checkField], wcslen(wbuffer), wbuffer);
    }

    // Skip bad.
    goto exit;

error:
    // Safe to pass NULL to SysFreeString (also to free).
    for (size_t i = 0; whitelist != NULL && i < *nwhitelist; i++) SysFreeString(whitelist[i].checkValue);
    free(whitelist);
    *nwhitelist = 0;
    whitelist = NULL;
exit:
    if (emptylineCompRes == REG_OK) regfree(&emptylineRegex);
    if (modlineCompRes == REG_OK) regfree(&modlineRegex);
    if (normlineCompRes == REG_OK) regfree(&normlineRegex);
    if (file != NULL) fclose(file);
    return whitelist;
}

static char IsExclusiveExists(WhitelistEntry *whitelist, size_t nwhitelist)
{
    for (int i = 0; i < cb.nwhitelist; i++)
    {
        if (whitelist[i].isExclusive) return TRUE;
    }

    return FALSE;
}

// Thank god for StackOverflow for delivering this holy function : https://stackoverflow.com/a/9589788/12553917.
static void PollRunningProcesses(WhitelistEntry *whitelist, size_t nwhitelist, char *isWhitelistedRunning, char *isExclusiveRunning)
{
    *isWhitelistedRunning = FALSE;
    *isExclusiveRunning = FALSE;
    
    if (nwhitelist == 0)
    {
        return;
    }

    // Run the WQL Query.
    // TODO: instead of iterating over all processes, be informed when a process is created or destroyed. Some interesting reading material on that:
    // https://stackoverflow.com/questions/3556048/how-to-detect-win32-process-creation-termination-in-c
    // https://www.codeproject.com/Articles/11985/Hooking-the-native-API-and-controlling-process-cre
    // https://docs.microsoft.com/en-us/windows/win32/wmisdk/example--receiving-event-notifications-through-wmi-?redirectedfrom=MSDN
    // If this is too difficult to do from C, I can write it in C++ and call it from C. It shouldn't be too hard to set up.
    IEnumWbemClassObject *enumWbem = NULL;

    // CBA to compose this string using procfield_str.
    if (FAILED(cb.wbemServices->lpVtbl->ExecQuery(cb.wbemServices, L"WQL", L"SELECT Name,CommandLine FROM Win32_Process",
               WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, NULL, &enumWbem)))
    {
        *isWhitelistedRunning = TRUE; // Unknown rules must not enable capture/patching.
        LOG_WARN("Cannot query whitelist processes; pausing until the next poll.");
        return;
    }

    // Iterate over the enumerator.
    IWbemClassObject *result = NULL;
    ULONG returnedCount = 0;

    HRESULT enumResult;
    while ((enumResult = enumWbem->lpVtbl->Next(enumWbem, 1000, 1, &result, &returnedCount)) == S_OK && returnedCount)
    {
        VARIANT field_variants[PROCFIELD_NUMOF];
        BSTR field_bstrs[PROCFIELD_NUMOF] = {0};
        BSTR field_trimmed_bstrs[PROCFIELD_NUMOF] = {0};

        for (int i = 0; i < PROCFIELD_NUMOF; i++)
        {
            VariantInit(&field_variants[i]);
            if (FAILED(result->lpVtbl->Get(result, procfield_str[i], 0, &field_variants[i], 0, 0)))
            {
                // Mark failed fields empty so we know not to free them.
                field_variants[i].vt = VT_EMPTY;
                continue;
            }

            if (field_variants[i].vt != VT_BSTR || !field_variants[i].bstrVal) {
                // the bstr arrays default to NULL so leave it that way in this case.
                continue;
            }

            field_bstrs[i] = SysAllocString(field_variants[i].bstrVal);
            if (field_bstrs[i]) field_trimmed_bstrs[i] = StripLeadingTrailingWhitespaceWide(field_bstrs[i]);
            else *isWhitelistedRunning = TRUE;
        }

        for (size_t i = 0; i < nwhitelist; i++)
        {
            WhitelistEntry *entry = &whitelist[i];

            if (IsWhitelistMatch(field_trimmed_bstrs, entry))
            {
                if (entry->isExclusive)
                {
                    *isExclusiveRunning = TRUE;
                }
                else
                {
                    *isWhitelistedRunning = TRUE;
                }
            }
        }

        for (int i = 0; i < PROCFIELD_NUMOF; i++)
        {
            if (field_bstrs[i] != NULL) SysFreeString(field_bstrs[i]);
            if (field_variants[i].vt != VT_EMPTY) VariantClear(&field_variants[i]);
        }

        result->lpVtbl->Release(result);
        pthread_mutex_lock(&glbl.lock);
        const BOOL stopping = glbl.isStopping;
        pthread_mutex_unlock(&glbl.lock);
        if (stopping) { enumResult = WBEM_S_TIMEDOUT; break; }
    }

    if (enumResult != WBEM_S_FALSE) {
        *isWhitelistedRunning = TRUE;
        LOG_WARN("Process enumeration incomplete (%#lx); pausing until the next poll.", enumResult);
    }
    enumWbem->lpVtbl->Release(enumWbem);
}

static wchar_t *StripLeadingTrailingWhitespaceWide(wchar_t *str)
{
    while (iswspace(*str)) str++;
    size_t len = wcslen(str);

    if (len > 0)
    {
        wchar_t *endstr = str + (len - 1);
        while (iswspace(*endstr)) *(endstr--) = L'\0';
    }

    return str;
}

static char IsWhitelistMatch(BSTR *fields, WhitelistEntry *entry)
{
    BSTR field = fields[entry->checkField];
    char isMatch;

    if (field == NULL)
    {
        return FALSE;
    }

    if (entry->isSubstring)
    {
        isMatch = wcsstr(field, entry->checkValue) != NULL;
    }
    else
    {
        isMatch = wcscmp(field, entry->checkValue) == 0;
    }

    if (isMatch)
    {
        LOG("Whitelist match! list type: %s, field: %ls,\n\tWhitelist: %ls\n\tProcess:   %ls",
            entry->isExclusive ? "exclusive" : "whitelist", procfield_str[entry->checkField],
            entry->checkValue, field);
    }

    return isMatch;
}

#pragma endregion // Whitelisting.
