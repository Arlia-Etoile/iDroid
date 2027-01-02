# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[2]
def block(source, signature):
    start=source.index(signature); end=source.index("{",start)+1; depth=1
    while depth:
        depth+=(source[end]=="{")-(source[end]=="}"); end+=1
    return source[start:end]

JAVA = 'public class CpuRefresh {\n static class Context {}\n static class Device { static Device current(Context c) { return new Device(); } }\n static class RefreshMode {\n  static int selected; int hz;\n  static RefreshMode forRenderer(Context c, Device device, boolean cpu) { if (!cpu) throw new AssertionError("wrong renderer"); RefreshMode m=new RefreshMode();m.hz=selected;return m; }\n }\n static float screen;\n static float allowedRate(Context c, boolean saver) { return screen; }\n __METHOD__\n public static void main(String[] args) {\n  for(int chosen:new int[]{0,30,60,90,120,144,240}) for(float hardware:new float[]{0,5,30,59.94f,60,90,120,144}) {\n   RefreshMode.selected=chosen;screen=hardware;\n   int expected=chosen<=0 || hardware<10 ? 0 : Math.round(Math.min(60,Math.min(chosen,hardware)));\n   int actual=limitedRate(new Context());\n   if(actual!=expected) throw new AssertionError("selected "+chosen+" at panel "+hardware+": "+actual+" != "+expected);\n  }\n  System.out.println("CPU refresh: selected equality, lower panel, Auto and missing rate: OK");\n }\n}\n'

class CpuRefreshLimitTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "requires JDK")
    def test_real_selected_rate_helper(self):
        source=(ROOT/"app/src/dev/idroid/panel/Gpu.java").read_text()
        method=block(source,"static int limitedRate(")
        with tempfile.TemporaryDirectory() as d:
            p=Path(d); (p/"CpuRefresh.java").write_text(JAVA.replace("__METHOD__",method))
            subprocess.run(["javac","--release","8","-d",d,str(p/"CpuRefresh.java")],check=True,timeout=30)
            subprocess.run(["java","-cp",d,"CpuRefresh"],check=True,timeout=30)
    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "requires JDK")
    def test_available_and_saved_limits(self):
        source = (ROOT / "app/src/dev/idroid/panel/Gpu.java").read_text()
        methods = "\n".join(block(source, signature) for signature in (
            "static boolean autoCapsTo60(", "static RefreshMode resolve(",
            "static RefreshMode effective(", "static List<RefreshMode> supportedForRates(",
            "private static boolean hasRate(", "private static float[] supportedDisplayRates(",
            "private static float allowedRate(", "static List<RefreshMode> supported("))
        # Use the actual enum entries, frequency values and tolerance. Only resource IDs are inert.
        entries = source[source.index("enum RefreshMode {"):source.index("static RefreshMode resolve(")]
        entries = re.sub(r"R\.string\.\w+", "0", entries)
        program = """
import java.util.*;
public ENTRIES
    enum Device {
        PHONE, PHONE_18, TV, MAC, VISION;
        boolean iphone() { return this == PHONE || this == PHONE_18; }
    }
    static class Build { static class VERSION { static int SDK_INT = 31; } }
    static class Settings { static class System {
        static float getFloat(Object c, String name, int fallback) { return 144; }
    }}
    static class Context {
        DisplayManager getSystemService(Class<?> type) { return new DisplayManager(); }
        Object getContentResolver() { return this; }
    }
    static class DisplayManager { Display getDisplay(int id) { return new Display(); } }
    static class ExternalDisplay { static Display pickDisplay(Context c) { return null; } }
    static class Display {
        static final int DEFAULT_DISPLAY = 0;
        static class Mode {
            int w; float hz;
            Mode(int w, float hz) { this.w = w; this.hz = hz; }
            int getPhysicalWidth() { return w; }
            int getPhysicalHeight() { return 2400; }
            float getRefreshRate() { return hz; }
            float[] getAlternativeRefreshRates() { return new float[]{w == 1080 ? 90 : 240}; }
        }
        Mode getMode() { return new Mode(1080, 60); }
        Mode[] getSupportedModes() { return new Mode[]{getMode(), new Mode(1080, 144), new Mode(1440, 240)}; }
    }
    METHODS
    public static void main(String[] args) {
        Context c = new Context();
        List<RefreshMode> offered = supported(c, Device.PHONE, false);
        if (!offered.equals(Arrays.asList(AUTO, HZ144, HZ90, HZ60, HZ30))
                || allowedRate(c, Device.PHONE, false) != 120 || allowedRate(c, Device.PHONE, true) != 60)
            throw new AssertionError("current resolution, alternative modes, upstream cap: " + offered);
        Build.VERSION.SDK_INT = 30;
        if (supported(c, Device.PHONE, false).contains(HZ90)) throw new AssertionError("pre-S display");
        float[] panel = {59.94f, 119.9f, 120, 144, 240};
        List<RefreshMode> gpu = supportedForRates(panel, false);
        List<RefreshMode> cpu = supportedForRates(panel, true);
        if (!gpu.equals(Arrays.asList(AUTO, HZ240, HZ144, HZ120, HZ60, HZ30)))
            throw new AssertionError(gpu);
        if (!cpu.equals(Arrays.asList(AUTO, HZ60, HZ30))
                || !cpu.equals(supportedForRates(new float[0], false)))
            throw new AssertionError(cpu);
        if (resolve(null, false, Device.TV, false) != HZ60 || resolve(null, false, Device.TV, true) != AUTO
                || resolve(null, false, Device.PHONE, false) != AUTO || resolve(null, true, Device.PHONE, false) != HZ60
                || resolve("AUTO", true, Device.TV, false) != AUTO || resolve("BAD", false, Device.TV, false) != AUTO)
            throw new AssertionError("defaults and legacy settings");
        RefreshMode saved = resolve("HZ120", false, Device.PHONE, false);
        RefreshMode missing = effective(saved, supportedForRates(new float[]{90}, false), false);
        if (autoCapsTo60(Device.PHONE, effective(saved, gpu, false).hz, true)
                || !autoCapsTo60(Device.PHONE, missing.hz, true) || !autoCapsTo60(Device.TV, saved.hz, true)
                || autoCapsTo60(Device.PHONE_18, saved.hz, true)
                || !autoCapsTo60(Device.PHONE_18, AUTO.hz, true)
                || autoCapsTo60(Device.PHONE, AUTO.hz, false))
            throw new AssertionError("light tier and display change");
        if (effective(HZ90, gpu, false) != AUTO || missing != AUTO
                || effective(saved, cpu, true) != HZ60 || effective(saved, gpu, false) != HZ120
                || effective(HZ90, supportedForRates(new float[]{90}, false), false) != HZ90)
            throw new AssertionError("saved display limit");
    }
}
"""
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / "RefreshMode.java"
            src.write_text(program.replace("ENTRIES", entries).replace("METHODS", methods))
            subprocess.run(["javac", "--release", "8", "-d", d, str(src)], check=True, timeout=30)
            subprocess.run(["java", "-cp", d, "RefreshMode"], check=True, timeout=30)

if __name__=="__main__": unittest.main()
