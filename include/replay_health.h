#ifndef REPLAY_HEALTH_H
#define REPLAY_HEALTH_H

#include <windows.h>
#include <stdint.h>
#include <stddef.h>

#define REPLAY_HEALTH_CONFIRM_MS UINT64_C(30000)
#define REPLAY_HEALTH_FRESH_MS UINT64_C(60000)
#define REPLAY_HEALTH_COOLDOWN_MS UINT64_C(300000)

typedef enum
{
    REPLAY_HEALTH_NONE,
    REPLAY_HEALTH_NOT_RECORDING,
    REPLAY_HEALTH_SAVE_REJECTED,
} ReplayHealthReason;

// Worker-owned, zero-initialized. The cursor prevents historical log messages
// from becoming new failures. No NVIDIA settings, files or processes are changed.
typedef struct
{
    BOOL hasCursor, dropLine;
    DWORD volume, indexHigh, indexLow;
    uint64_t offset;
    char line[1024], json[512];
    size_t lineUsed, jsonUsed;
    uint64_t jsonTime;
    BOOL suspect, recording, blockedUntilHealthy;
    uint64_t suspectSince, lastEvidenceAt, recordingSince, cooldownUntil;
    ReplayHealthReason reason;
} ReplayHealth;

// eligible means the option is enabled, replay is ON, and current desktop,
// physical input, pause and process rules permit a repair. NVIDIA desktop
// capture preferences are checked here as well: waiting for a game is normal.
// Returns true only for a fresh, sustained failure with no later recovery.
BOOL PollReplayHealth(ReplayHealth *state, BOOL eligible, uint64_t now);

// Call for every non-cancelled repair, including RDP repairs and failed API
// attempts. Another health repair needs real recording evidence and cooldown.
void ReplayHealthRepairAttempted(ReplayHealth *state, uint64_t now);

#endif
