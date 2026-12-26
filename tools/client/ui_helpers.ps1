if (!('PicoUi' -as [type])) {
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class PicoUi {
    [DllImport("user32", CharSet=CharSet.Unicode)] static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string cls, string text);
    [DllImport("user32")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint process);
    [DllImport("user32")] public static extern IntPtr GetDlgItem(IntPtr window, int id);
    [DllImport("user32")] public static extern IntPtr GetParent(IntPtr window);
    [DllImport("user32")] public static extern bool ShowWindowAsync(IntPtr hwnd, int cmd);
    [DllImport("user32")] public static extern bool GetClientRect(IntPtr window, [Out] int[] rect);
    [DllImport("user32")] public static extern bool PostMessageW(IntPtr window, int msg, IntPtr wp, IntPtr lp);
    [DllImport("user32")] public static extern bool IsWindowEnabled(IntPtr window);
    [DllImport("user32")] public static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32")] public static extern int GetWindowLongW(IntPtr window, int index);
    [DllImport("user32")] static extern IntPtr SendMessageTimeoutW(IntPtr window, int msg, IntPtr wp, IntPtr lp, int flags, int ms, out IntPtr result);
    [DllImport("user32")] public static extern IntPtr GetWindowDpiAwarenessContext(IntPtr window);
    [DllImport("user32")] public static extern bool AreDpiAwarenessContextsEqual(IntPtr a, IntPtr b);
    [DllImport("user32", CharSet=CharSet.Unicode)] static extern int GetWindowTextW(IntPtr window, StringBuilder text, int count);
    public static string Caption(IntPtr window) {
        var text = new StringBuilder(256);
        GetWindowTextW(window, text, text.Capacity);
        return text.ToString();
    }
    public static void Text(IntPtr window, int msg, string text) {
        IntPtr ptr = Marshal.StringToHGlobalUni(text);
        try {
            IntPtr value;
            if (SendMessageTimeoutW(window,msg,IntPtr.Zero,ptr,2,3000,out value)==IntPtr.Zero)
                throw new Exception("UI text message failed");
        } finally { Marshal.FreeHGlobal(ptr); }
    }
    public static long Send(IntPtr window, int msg, int wp=0, int lp=0) {
        IntPtr value;
        if (window == IntPtr.Zero || SendMessageTimeoutW(window,msg,(IntPtr)wp,(IntPtr)lp,2,3000,out value)==IntPtr.Zero)
            throw new Exception("UI message failed: " + msg);
        return value.ToInt64();
    }
    public static IntPtr Find(int process, string cls) {
        IntPtr w = IntPtr.Zero;
        while ((w=FindWindowEx(IntPtr.Zero,w,cls,null))!=IntPtr.Zero) {
            uint id; GetWindowThreadProcessId(w,out id);
            if (id==process && (cls=="PicoWispNativeWindow" || IsWindowVisible(w))) return w;
        }
        return IntPtr.Zero;
    }
}
"@
}
function Window([string]$cls) {
    for ($n=0; $n -lt 60; ++$n) {
        $w = [PicoUi]::Find($app.Id,$cls)
        if ($w -ne [IntPtr]::Zero) { return $w }
        Start-Sleep -Milliseconds 50
    }
    throw "Missing $cls"
}
