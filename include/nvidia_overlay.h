#ifndef NVIDIA_OVERLAY_H
#define NVIDIA_OVERLAY_H

#include <windows.h>

typedef enum
{
    OVERLAY_STATE_UNKNOWN = -1,
    OVERLAY_STATE_DISABLED = 0,
    OVERLAY_STATE_ENABLED = 1,
} OverlayState;

typedef enum
{
    OVERLAY_REPAIR_OK,
    OVERLAY_REPAIR_DISABLED,
    OVERLAY_REPAIR_UNAVAILABLE,
    OVERLAY_REPAIR_CANCELLED,
    OVERLAY_REPAIR_FAILED,
    OVERLAY_REPAIR_RESTORE_FAILED,
} OverlayRepairResult;

typedef enum
{
    OVERLAY_ENABLE_OK,
    OVERLAY_ENABLE_UNAVAILABLE,
    OVERLAY_ENABLE_CANCELLED,
    OVERLAY_ENABLE_FAILED,
} OverlayEnableResult;

// Rechecked after loading NVIDIA's API and immediately before mutating the
// overlay. For RepairNvidiaOverlay, once disabled, restoring its original
// enabled state takes priority over cancellation. Neither sends a shortcut.
typedef BOOL (*OverlayRepairAllowedFn)(void);
OverlayState QueryNvidiaOverlayState(void);
OverlayRepairResult RepairNvidiaOverlay(OverlayRepairAllowedFn allowed, HRESULT *error);
OverlayEnableResult EnableNvidiaOverlay(OverlayRepairAllowedFn allowed, HRESULT *error);

#endif
