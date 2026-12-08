#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Device interface GUID for vdisplay-idd Virtual Display Adapter (UMDF2 + IddCx).
// {9c41f7b2-3e84-4d29-a61f-5b82e094c3d7}
#ifdef DEFINE_GUID
DEFINE_GUID(
    GUID_DEVINTERFACE_VDISPLAY_IDD,
    0x9c41f7b2, 0x3e84, 0x4d29,
    0xa6, 0x1f, 0x5b, 0x82, 0xe0, 0x94, 0xc3, 0xd7);
#endif

#define VDISPLAY_IDD_PROTOCOL_VERSION 1u

#define VDISPLAY_IDD_HWID_ROOT L"Root\\VDisplayIdd"
#define VDISPLAY_IDD_HWID_SW   L"VDisplayIdd"

// FILE_DEVICE_VIDEO (0x00000023), METHOD_BUFFERED (0), FILE_ANY_ACCESS (0)
#define IOCTL_VDISPLAY_IDD_PING     CTL_CODE(0x00000023, 0x800, 0, 0)
#define IOCTL_VDISPLAY_IDD_SET_MODE CTL_CODE(0x00000023, 0x801, 0, 0)
#define IOCTL_VDISPLAY_IDD_UNPLUG   CTL_CODE(0x00000023, 0x802, 0, 0)

// Flags for VDISPLAY_IDD_MODE_REQ::flags
// Force a monitor departure + arrival cycle instead of an in-place mode update.
#define VDISPLAY_IDD_FLAG_FORCE_REPLUG 0x00000001u
// Keep the virtual monitor plugged in after the caller closes its file handle.
// When omitted, closing the owning handle automatically unplugs the display.
#define VDISPLAY_IDD_FLAG_PERSIST      0x00000002u

typedef struct _VDISPLAY_IDD_MODE_REQ {
    uint32_t width;       // Backing pixel width (320..=3840)
    uint32_t height;      // Backing pixel height (320..=3840)
    uint32_t refresh_hz;  // Target refresh rate (30..=120, default 60)
    uint32_t flags;       // VDISPLAY_IDD_FLAG_*
} VDISPLAY_IDD_MODE_REQ;

typedef struct _VDISPLAY_IDD_STATUS {
    uint32_t version;           // VDISPLAY_IDD_PROTOCOL_VERSION
    uint32_t plugged;           // 0 = unplugged, 1 = monitor present
    uint32_t width;             // Active mode width (0 when unplugged)
    uint32_t height;            // Active mode height (0 when unplugged)
    uint32_t refresh_hz;        // Active refresh rate (0 when unplugged)
    uint32_t connector_index;   // Always 0 for single-monitor adapter
    uint32_t adapter_luid_low;  // Render adapter LUID.LowPart (0 until swapchain assigned)
    int32_t  adapter_luid_high; // Render adapter LUID.HighPart
} VDISPLAY_IDD_STATUS;

#ifdef __cplusplus
}
#endif
