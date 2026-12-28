# Per-monitor wallpaper through IDesktopWallpaper (shell COM API). Dot-sourced by install.ps1 and uninstall.ps1.
# The interface is not IDispatch, so it is declared here and called from C#. Methods are in vtable order.
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace Aerial {
    [StructLayout(LayoutKind.Sequential)]
    public struct Rect { public int Left, Top, Right, Bottom; }

    [ComImport, Guid("B92B56A9-8B55-4E14-9A89-0199BBB6F93B"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IDesktopWallpaper {
        void SetWallpaper([MarshalAs(UnmanagedType.LPWStr)] string monitorID, [MarshalAs(UnmanagedType.LPWStr)] string wallpaper);
        [return: MarshalAs(UnmanagedType.LPWStr)]
        string GetWallpaper([MarshalAs(UnmanagedType.LPWStr)] string monitorID);
        [return: MarshalAs(UnmanagedType.LPWStr)]
        string GetMonitorDevicePathAt(uint monitorIndex);
        uint GetMonitorDevicePathCount();
        [PreserveSig] int GetMonitorRECT([MarshalAs(UnmanagedType.LPWStr)] string monitorID, out Rect displayRect);
        void SetBackgroundColor(uint color);
        uint GetBackgroundColor();
        void SetPosition(int position);
        int GetPosition();
    }

    public class WallpaperMonitor {
        public string Id, Path;
        public int Left, Top, Width, Height;
    }

    public static class DesktopWallpaper {
        [DllImport("user32.dll")] static extern bool SetProcessDpiAwarenessContext(IntPtr context);

        static IDesktopWallpaper Create() {
            SetProcessDpiAwarenessContext(new IntPtr(-4));   // per monitor v2: physical pixels, as the player sees them
            return (IDesktopWallpaper)Activator.CreateInstance(Type.GetTypeFromCLSID(new Guid("C2CF3110-460E-4fc1-B9D0-8A1C0C9CC4BD")));
        }

        // connected monitors only (the shell also lists monitors that were unplugged)
        public static WallpaperMonitor[] GetMonitors() {
            IDesktopWallpaper dw = Create();
            List<WallpaperMonitor> list = new List<WallpaperMonitor>();
            uint count = dw.GetMonitorDevicePathCount();
            for (uint i = 0; i < count; i++) {
                string id = dw.GetMonitorDevicePathAt(i);
                Rect r;
                if (String.IsNullOrEmpty(id) || dw.GetMonitorRECT(id, out r) != 0 || r.Right <= r.Left || r.Bottom <= r.Top) continue;
                WallpaperMonitor m = new WallpaperMonitor();
                m.Id = id; m.Path = dw.GetWallpaper(id);
                m.Left = r.Left; m.Top = r.Top; m.Width = r.Right - r.Left; m.Height = r.Bottom - r.Top;
                list.Add(m);
            }
            return list.ToArray();
        }
        public static void SetWallpaper(string id, string path) { Create().SetWallpaper(id, path); }
        public static int GetPosition() { return Create().GetPosition(); }
        public static void SetPosition(int position) { Create().SetPosition(position); }   // 4 = fill
    }
}
'@
