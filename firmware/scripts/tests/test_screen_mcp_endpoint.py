"""Host checks for screen endpoint trust boundaries and reconnect routing."""

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class ScreenMcpEndpointPolicyTest(unittest.TestCase):
    def test_endpoint_tool_and_connection_boundaries(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("requires a host C++20 compiler")
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            source = directory / "policy.cc"
            executable = directory / ("policy.exe" if os.name == "nt" else "policy")
            source.write_text(
                r'''
#include "screen_mcp_endpoint.h"
#include <cassert>
#include <string>
using namespace screen_mcp_detail;
int main() {
    const std::string prefix = "wss://api.xiaozhi.me/mcp/?token=";
    const std::string token = "aaaaaaaa.bbbbbbbb.cccccccc";
    assert(ValidEndpoint(prefix + token));
    assert(!ValidEndpoint("ws://api.xiaozhi.me/mcp/?token=" + token));
    assert(!ValidEndpoint("wss://api.xiaozhi.me.evil/mcp/?token=" + token));
    assert(!ValidEndpoint("wss://api.xiaozhi.me@evil/mcp/?token=" + token));
    assert(!ValidEndpoint(prefix + token + "&host=evil"));
    assert(!ValidEndpoint(prefix + token + "\r\nX-Evil: yes"));
    assert(!ValidEndpoint(prefix + "aaaaaaaa..cccccccc"));
    assert(!ValidEndpoint(prefix + "aaaaaaaa.bbbbbbbb."));
    assert(!ValidEndpoint(prefix + "aaaaaaaa.bbbbbbbb.cccccccc.extra"));
    assert(!ValidEndpoint(prefix + std::string(2048, 'a') + ".b.c"));
    assert(IsScreenTool("self.screen.set_emotion"));
    assert(IsScreenTool("self.screen.show_text"));
    assert(IsScreenTool("self.screen.get_state"));
    assert(!IsScreenTool("self.screen.reboot"));
    assert(!IsScreenTool("self.system.reboot"));
    assert(!IsScreenTool("self.screen.show_text.evil"));
    assert(IsAllowedTool("self.audio_speaker.set_volume", true));
    assert(IsAllowedTool("self.get_device_status", true));
    assert(!IsAllowedTool("self.audio_speaker.set_volume", false));
    assert(!IsAllowedTool("self.get_device_status", false));
    for (auto name : {"self.environment.get_current", "self.motor.run",
                      "self.motor.stop", "self.motor.get_state"}) {
        assert(IsAllowedTool(name, true));
        assert(!IsAllowedTool(name, false));
    }
    assert(!IsAllowedTool("self.reboot", true));
    assert(RouteIsCurrent(false, 7, 7, true));
    assert(!RouteIsCurrent(false, 6, 7, true));
    assert(!RouteIsCurrent(false, 7, 7, false));
    assert(RouteIsCurrent(true, 0, 7, false));
}
''',
                encoding="utf-8",
            )
            build = subprocess.run(
                [
                    *compiler,
                    "-std=c++20",
                    "-I",
                    str(ROOT / "main/boards/prechin-s3-tft-sensors"),
                    str(source),
                    "-o",
                    str(executable),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(executable)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
