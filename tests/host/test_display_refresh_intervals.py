# SPDX-License-Identifier: GPL-3.0-or-later
"""Real registry function and guest clock units; inherited #278 fixture."""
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

NATIVE = '\n#include <algorithm>\n#include <cassert>\n#include <cstdint>\n#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n#include <string>\n#include <vector>\n#include "kernel/commpage.h"\nnamespace commpage = idroid::commpage;\nnamespace hostlink { int g_refresh_hz = 60; }\nnamespace identity {\nbool mac() { return false; }\n}\nuint32_t g_panel_width = 0, g_panel_height = 0;\nconstexpr uint32_t kPanelWidth = 1170, kPanelHeight = 2532, kPanelPpi = 460;\n__VALUES__\nstruct Node { std::string cls; Value props; };\nstd::vector<Node> g_nodes;\n__FUNCTIONS__\nvoid check(bool ok, const char* reason) {\n  if (!ok) { fprintf(stderr, "%s\\n", reason); exit(1); }\n}\nuint64_t number(const Value& dict, const char* key) {\n  const Value* v = dict.get(key);\n  check(v && v->t == Value::kNumber && v->bits == 64, "refresh field must be a 64-bit integer");\n  return v->num;\n}\nvoid registry() {\n  for (int hz : {30, 60, 90, 120, 144, 240}) {\n    hostlink::g_refresh_hz = hz;\n    Node phone{"IOMobileFramebufferShim", {}}, mac = phone, other{"OtherDisplay", {}};\n    Value timings, elem, axis;\n    timings.t = Value::kArray;\n    set_prop(axis, "Active", make_num(1170, 32));\n    set_prop(elem, "HorizontalAttributes", axis);\n    set_prop(elem, "VerticalAttributes", axis);\n    timings.arr.push_back(elem);\n    set_prop(mac.props, "TimingElements", timings);\n    g_nodes = {phone, mac, other};\n    sync_display_timing();\n    for (unsigned i : {0u, 1u}) {\n      const Value* rate = g_nodes[i].props.get("IOMFBDisplayRefresh");\n      check(rate && rate->t == Value::kDict, "refresh dictionary missing from the phone framebuffer");\n      check(rate->dict.size() == 6, "refresh dictionary shape");\n      const uint64_t fixed = number(*rate, "displayMinRefreshInterval");\n      const uint64_t ticks = number(*rate, "displayMinRefreshIntervalMachTime");\n      check(fixed == (uint64_t{1} << 32) / hz, "refresh seconds must be 32.32, not nanoseconds");\n      check(ticks == idroid::commpage::kFrequency / hz, "refresh ticks must use the guest clock, not Android ns");\n      check(number(*rate, "displayMaxRefreshInterval") == fixed &&\n            number(*rate, "displayMaxRefreshIntervalMachTime") == ticks,\n            "fixed session must not claim an unsupported adaptive range");\n      check(!number(*rate, "displayRefreshStep") && !number(*rate, "displayRefreshStepMachTime"),\n            "fixed session must not invent refresh steps");\n    }\n    check(!g_nodes[2].props.get("IOMFBDisplayRefresh"), "unrelated service changed");\n    const Value& attrs = *g_nodes[1].props.get("TimingElements")->arr[0].get("VerticalAttributes");\n    check(attrs.get("PreciseSyncRate")->num == (uint64_t(hz) << 16), "existing mode timing lost");\n    check(!g_nodes[0].props.get("TimingElements"), "phone must not invent a timing mode");\n  }\n  // A second boot/process must replace the old rate rather than retain a 60 Hz answer.\n  hostlink::g_refresh_hz = 60; sync_display_timing();\n  hostlink::g_refresh_hz = 120; sync_display_timing();\n  check(number(*g_nodes[0].props.get("IOMFBDisplayRefresh"), "displayMinRefreshIntervalMachTime") == 200000,\n        "reused registry retained 60 Hz");\n  hostlink::g_refresh_hz = 0;\n  g_nodes = {{"IOMobileFramebufferShim", {}}};\n  sync_display_timing();\n  check(!g_nodes[0].props.get("IOMFBDisplayRefresh"), "unknown rate advertised a capability");\n  puts("registry: phone without timings, Mac timing, 30/60/90/120/144/240 Hz and guest tick units passed");\n}\nint main() { registry(); }\n'

class DisplayRefreshIntervalsTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which(os.environ.get("CXX","c++")), "requires a C++ compiler")
    def test_phone_interval_dictionary(self):
        source=(ROOT/"kernel/iokit.cpp").read_text()
        values="struct DictEntry;\n"+source[source.index("struct Value {"):source.index("bool equal(const Value&")]
        functions="\n".join(block(source,s) for s in ("Value make_num(","void set_prop(","void sync_display_timing("))
        text=NATIVE.replace("__VALUES__",values).replace("__FUNCTIONS__",functions)
        with tempfile.TemporaryDirectory() as d:
            p=Path(d); (p/"refresh.cpp").write_text(text)
            subprocess.run([os.environ.get("CXX","c++"),"-std=c++20","-O1","-g","-Wall","-Wextra","-Werror",
                            "-fsanitize=address,undefined","-fno-omit-frame-pointer","-I",str(ROOT),str(p/"refresh.cpp"),"-o",str(p/"refresh")],check=True,timeout=60)
            subprocess.run([str(p/"refresh")],check=True,timeout=30)
if __name__=="__main__": unittest.main()
