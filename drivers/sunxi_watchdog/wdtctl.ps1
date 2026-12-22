# SPDX-License-Identifier: GPL-2.0-or-later
# wdtctl.ps1: control sunxi_watchdog through GUID_DEVINTERFACE_SUNXI_WATCHDOG
# (run as Administrator).
#   wdtctl.ps1 query
#   wdtctl.ps1 config -Enable 1 -Timeout 16
#   wdtctl.ps1 heartbeat -Seconds 10 [-Count N -IntervalMs 2000] [-HoldMs M]
#       heartbeat N times, then keep the handle M ms without beating (M > Seconds*1000:
#       TEST of a missed heartbeat, the board resets), then close
#   wdtctl.ps1 starve                                             TEST: stop feeding, the board resets
param([Parameter(Mandatory)][ValidateSet('query', 'config', 'heartbeat', 'starve')][string]$Action,
      [int]$Enable = 1, [int]$Timeout = 16, [int]$Seconds = 10, [int]$Count = 1, [int]$IntervalMs = 2000,
      [int]$HoldMs = 0)
Add-Type @"
using System; using System.Runtime.InteropServices; using Microsoft.Win32.SafeHandles;
public static class Wdt {
  static Guid If = new Guid("7731768c-1597-45c8-9a2a-4a1294977aaf");
  [DllImport("cfgmgr32.dll", CharSet=CharSet.Unicode)] static extern int CM_Get_Device_Interface_List_SizeW(out int len, ref Guid g, string id, int flags);
  [DllImport("cfgmgr32.dll", CharSet=CharSet.Unicode)] static extern int CM_Get_Device_Interface_ListW(ref Guid g, string id, char[] buf, int len, int flags);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern SafeFileHandle CreateFileW(string n, uint a, uint s, IntPtr sa, uint c, uint f, IntPtr t);
  [DllImport("kernel32.dll", SetLastError=true)] static extern bool DeviceIoControl(SafeFileHandle h, uint code, byte[] inb, int inl, byte[] outb, int outl, out int ret, IntPtr ov);
  static uint Ctl(uint fn, uint access) { return (0x22u << 16) | (access << 14) | ((0x900u + fn) << 2); }
  public static readonly uint Query = Ctl(0, 0), Configure = Ctl(1, 2), Heartbeat = Ctl(2, 2), Starve = Ctl(3, 2);
  public static string Path() {
    int len; Guid g = If;
    if (CM_Get_Device_Interface_List_SizeW(out len, ref g, null, 0) != 0 || len <= 1) return null;
    char[] buf = new char[len];
    if (CM_Get_Device_Interface_ListW(ref g, null, buf, len, 0) != 0) return null;
    string s = new string(buf); int z = s.IndexOf('\0'); return z > 0 ? s.Substring(0, z) : null;
  }
  public static SafeFileHandle Open() {
    string p = Path(); if (p == null) throw new Exception("no sunxi_watchdog device interface");
    SafeFileHandle h = CreateFileW(p, 0xC0000000, 3, IntPtr.Zero, 3, 0, IntPtr.Zero);
    if (h.IsInvalid) throw new Exception("open failed: " + Marshal.GetLastWin32Error()); return h;
  }
  public static byte[] Io(SafeFileHandle h, uint code, byte[] inb, int outl) {
    byte[] outb = new byte[outl]; int ret;
    if (!DeviceIoControl(h, code, inb, inb == null ? 0 : inb.Length, outb, outl, out ret, IntPtr.Zero))
      throw new Exception("ioctl 0x" + code.ToString("x") + " failed: " + Marshal.GetLastWin32Error());
    Array.Resize(ref outb, ret); return outb;
  }
  public static byte[] U32(params uint[] v) { byte[] b = new byte[v.Length * 4]; for (int i = 0; i < v.Length; i++) BitConverter.GetBytes(v[i]).CopyTo(b, i * 4); return b; }
}
"@
$h = [Wdt]::Open()
try {
    switch ($Action) {
        'query' {
            $b = [Wdt]::Io($h, [Wdt]::Query, $null, 72)
            $u = { param($i) [BitConverter]::ToUInt32($b, $i * 4) }
            $reasons = 'Armed', 'DisabledByPolicy', 'DisabledDebugger', 'NotInD0', 'HardwareError'
            [pscustomobject]@{
                Version = & $u 0; Reason = $reasons[(& $u 1)]; Armed = & $u 2; TimeoutSeconds = & $u 3; FeedPeriodMs = & $u 4
                Starving = & $u 5; HeartbeatSeconds = & $u 6; HeartbeatMissed = & $u 7; KernelDebugger = & $u 8
                ArmWithDebugger = & $u 9; ResetAfterBugcheck = & $u 10; Mode = '0x{0:X8}' -f (& $u 11); Cfg = '0x{0:X8}' -f (& $u 12)
                FeedCount = [BitConverter]::ToUInt64($b, 56); LastFeedAgeMs = [BitConverter]::ToUInt64($b, 64)
            } | Format-List
        }
        'config' { [void][Wdt]::Io($h, [Wdt]::Configure, [Wdt]::U32(1, $Enable, $Timeout), 0); "configured Enable=$Enable Timeout=$Timeout" }
        'heartbeat' {
            for ($i = 0; $i -lt $Count; $i++) {
                [void][Wdt]::Io($h, [Wdt]::Heartbeat, [Wdt]::U32(1, $Seconds), 0); "heartbeat $($i + 1)/$Count ($Seconds s)"
                if ($i + 1 -lt $Count) { [Threading.Thread]::Sleep($IntervalMs) }
            }
            if ($HoldMs -gt 0) { "holding the handle $HoldMs ms without heartbeats"; [Threading.Thread]::Sleep($HoldMs) }
        }
        'starve' { [void][Wdt]::Io($h, [Wdt]::Starve, [Wdt]::U32(0x57445453), 0); "starving: the board resets within the timeout" }
    }
} finally { $h.Dispose() }
