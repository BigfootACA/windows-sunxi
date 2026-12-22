/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * sunxi_watchdog user interface (interface version 1).
 *
 * Open the device interface GUID_DEVINTERFACE_SUNXI_WATCHDOG (Administrators
 * and SYSTEM only). All IOCTLs are METHOD_BUFFERED.
 *
 *   QUERY      -> SUNXI_WDT_STATUS
 *   CONFIGURE  <- SUNXI_WDT_CONFIG     enable/disable, timeout (until reboot;
 *                                      the service Parameters key is the
 *                                      persistent default)
 *   HEARTBEAT  <- SUNXI_WDT_HEARTBEAT  Seconds > 0: this handle must call
 *                                      HEARTBEAT again within Seconds or
 *                                      the driver stops feeding and the
 *                                      board resets. Seconds = 0, or closing
 *                                      the handle, ends the obligation.
 *   TEST_STARVE <- ULONG SUNXI_WDT_STARVE_MAGIC
 *                                      stop feeding now: the board must
 *                                      reset within TimeoutSeconds. Test
 *                                      only.
 */
#pragma once

// {7731768c-1597-45c8-9a2a-4a1294977aaf}
DEFINE_GUID(GUID_DEVINTERFACE_SUNXI_WATCHDOG,
    0x7731768c, 0x1597, 0x45c8, 0x9a, 0x2a, 0x4a, 0x12, 0x94, 0x97, 0x7a, 0xaf);

#define SUNXI_WDT_INTERFACE_VERSION 1

#define SUNXI_WDT_IOCTL(fn, access) CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900 + (fn), METHOD_BUFFERED, access)
#define IOCTL_SUNXI_WDT_QUERY       SUNXI_WDT_IOCTL(0, FILE_ANY_ACCESS)
#define IOCTL_SUNXI_WDT_CONFIGURE   SUNXI_WDT_IOCTL(1, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_WDT_HEARTBEAT   SUNXI_WDT_IOCTL(2, FILE_WRITE_ACCESS)
#define IOCTL_SUNXI_WDT_TEST_STARVE SUNXI_WDT_IOCTL(3, FILE_WRITE_ACCESS)

#define SUNXI_WDT_STARVE_MAGIC 0x57445453u   // 'WDTS'

// Why the hardware watchdog is not armed (SUNXI_WDT_STATUS.Reason).
typedef enum {
    SunxiWdtArmed = 0,
    SunxiWdtDisabledByPolicy = 1,     // Enabled = 0 (registry or CONFIGURE)
    SunxiWdtDisabledDebugger = 2,     // kernel debugger enabled, ArmWithDebugger = 0
    SunxiWdtNotInD0 = 3,              // device not started / powered down
    SunxiWdtHardwareError = 4         // the watchdog did not take the mode
} SUNXI_WDT_REASON;

typedef struct {
    ULONG Version;               // SUNXI_WDT_INTERFACE_VERSION
    ULONG Reason;                // SUNXI_WDT_REASON
    ULONG Armed;                 // 1: the hardware counts and resets the system on expiry
    ULONG TimeoutSeconds;        // effective hardware timeout
    ULONG FeedPeriodMs;
    ULONG Starving;              // TEST_STARVE issued
    ULONG HeartbeatSeconds;      // 0: no heartbeat owner
    ULONG HeartbeatMissed;       // a heartbeat deadline passed: feeding stopped
    ULONG KernelDebugger;        // KD_DEBUGGER_ENABLED
    ULONG ArmWithDebugger;
    ULONG ResetAfterBugcheck;
    ULONG ModeRegister;          // WDT_MODE as read back
    ULONG ConfigRegister;        // WDT_CFG as read back
    ULONG Reserved;
    ULONGLONG FeedCount;
    ULONGLONG LastFeedAgeMs;     // since the last feed (MAXULONGLONG: never)
} SUNXI_WDT_STATUS;

typedef struct {
    ULONG Version;               // SUNXI_WDT_INTERFACE_VERSION
    ULONG Enable;                // 0 / 1
    ULONG TimeoutSeconds;        // 1..16, rounded up to a hardware interval
} SUNXI_WDT_CONFIG;

typedef struct {
    ULONG Version;               // SUNXI_WDT_INTERFACE_VERSION
    ULONG Seconds;               // 0 ends the heartbeat obligation; max 3600
} SUNXI_WDT_HEARTBEAT;
