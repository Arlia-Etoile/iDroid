# SPDX-License-Identifier: GPL-3.0-or-later
from pathlib import Path
import os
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

JAVA = 'public class CpuRefresh {\n static class Context {}\n static class RefreshMode {\n  static int selected; int hz;\n  static RefreshMode current(Context c, boolean cpu) { if (!cpu) throw new AssertionError("wrong renderer"); RefreshMode m=new RefreshMode();m.hz=selected;return m; }\n }\n static float screen;\n static float allowedRate(Context c, boolean saver) { return screen; }\n __METHOD__\n public static void main(String[] args) {\n  for(int chosen:new int[]{0,30,60,90,120,144,240}) for(float hardware:new float[]{0,5,30,59.94f,60,90,120,144}) {\n   RefreshMode.selected=chosen;screen=hardware;\n   int expected=chosen<=0 || hardware<10 ? 0 : Math.round(Math.min(60,Math.min(chosen,hardware)));\n   int actual=limitedRate(new Context());\n   if(actual!=expected) throw new AssertionError("selected "+chosen+" at panel "+hardware+": "+actual+" != "+expected);\n  }\n  System.out.println("CPU refresh: selected equality, lower panel, Auto and missing rate: OK");\n }\n}\n'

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
            "static RefreshMode effective(", "static List<RefreshMode> supportedForRates(",
            "private static boolean hasRate("))
        program = """
import java.util.*;
public enum RefreshMode {
    AUTO(0), HZ240(240), HZ144(144), HZ120(120), HZ90(90), HZ60(60), HZ30(30);
    private static final float RATE_TOLERANCE_HZ = 1.5f;
    final int hz;
    RefreshMode(int hz) { this.hz = hz; }
    METHODS
    public static void main(String[] args) {
        float[] panel = {59.94f, 119.9f, 120, 144, 240};
        List<RefreshMode> gpu = supportedForRates(panel, false);
        List<RefreshMode> cpu = supportedForRates(panel, true);
        if (!gpu.equals(Arrays.asList(AUTO, HZ240, HZ144, HZ120, HZ60, HZ30)))
            throw new AssertionError(gpu);
        if (!cpu.equals(Arrays.asList(AUTO, HZ60, HZ30))
                || !cpu.equals(supportedForRates(new float[0], false)))
            throw new AssertionError(cpu);
        if (effective("HZ90", gpu, false) != AUTO || effective("BAD", gpu, false) != AUTO
                || effective("HZ120", cpu, true) != HZ60 || effective("HZ120", gpu, false) != HZ120
                || effective("HZ90", supportedForRates(new float[]{90}, false), false) != HZ90)
            throw new AssertionError("saved display limit");
    }
}
"""
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / "RefreshMode.java"
            src.write_text(program.replace("METHODS", methods))
            subprocess.run(["javac", "--release", "8", "-d", d, str(src)], check=True, timeout=30)
            subprocess.run(["java", "-cp", d, "RefreshMode"], check=True, timeout=30)

if __name__=="__main__": unittest.main()
