# SPDX-License-Identifier: GPL-3.0-or-later

"""CI keeps the unified daemon's build (.github/workflows/apk.yml) under a key of the directories
it is made from. A source the key does not name would change and the old daemon be packed."""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DAEMON = ROOT / "guest/daemon"
SEARCH = [DAEMON / "Native", DAEMON / "Native/Include"]
INCLUDE = re.compile(r'^\s*#\s*(?:include|import|embed)\s+"([^"]+)"', re.M)


def sources():
    """Every file the daemon is compiled from, through its quoted includes."""
    todo = [f for d in ("Native", "Daemon") for f in (DAEMON / d).rglob("*") if f.is_file()]
    seen = set()
    while todo:
        file = todo.pop().resolve()
        if file in seen:
            continue
        seen.add(file)
        for name in INCLUDE.findall(file.read_text(errors="replace")):
            found = next((d / name for d in [file.parent, *SEARCH] if (d / name).is_file()), None)
            if found:
                todo.append(found)
    return sorted(f.relative_to(ROOT).as_posix() for f in seen)


class DaemonCacheKey(unittest.TestCase):
    def test_key_names_every_source(self):
        workflow = (ROOT / ".github/workflows/apk.yml").read_text()
        key = re.search(r"key: daemon-xcode-\S+ .*?hashFiles\((.*)\)", workflow)
        self.assertIsNotNone(key, "apk.yml has no daemon- cache key")
        patterns = re.findall(r"'([^']+)'", key[1])
        self.assertIn("scripts/build-daemon.sh", patterns)
        roots = tuple(p[:-2] for p in patterns if p.endswith("/**"))
        files = sources()
        self.assertTrue(any(not f.startswith("guest/daemon/") for f in files), "no include was followed")
        missing = [f for f in files if not f.startswith(roots)]
        self.assertEqual(missing, [], "add their directories to the daemon- key in apk.yml")


if __name__ == "__main__":
    unittest.main()
