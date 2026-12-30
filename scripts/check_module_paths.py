#!/usr/bin/env python3
"""Exercise source identity with an editor buffer and real filesystem links."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


def check(path, source, error=None):
    proc = subprocess.run([sys.argv[1], str(path)], cwd=path.parent, input=source,
                          capture_output=True, text=True, timeout=10)
    result = json.loads(proc.stdout)
    if error is None:
        assert proc.returncode == 0 and result["status"] == "ok", result
    else:
        assert proc.returncode == 1 and len(result["errors"]) == 1, result
        diagnostic = result["errors"][0]
        assert error in diagnostic["message"], result
        assert Path(diagnostic["file"]) == path and diagnostic["line"] == 2, result


with tempfile.TemporaryDirectory() as temp:
    root = Path(temp).resolve()
    project = root / "project"
    project.mkdir()
    entry = project / "entry.qu"
    entry.write_text('module "stale"; i32 broken() { return nope(); }', encoding="utf-8")
    part = project / "part.qu"
    part.write_text('module "a"; load "./entry"; i32 answer() { return local(); }', encoding="utf-8")
    source = 'module "a";\nload "part";\n@private i32 local() { return 42; }\n'
    check(entry, source)
    check(entry, 'module "a";\nload "missing";\n', "Unknown imported module")
    check(entry, 'module "a";\nload "C:\\outside";\n', "Invalid module path")

    (root / "outside.qu").write_text('module "other";', encoding="utf-8")
    check(entry, 'module "a";\nload "../outside";\n')
    try:
        (project / "alias.qu").symlink_to(part)
        (project / "escape.qu").symlink_to(root / "outside.qu")
    except OSError as exc:
        print("Skipping symlink checks", exc)
    else:
        check(entry, source + 'load "alias";\n')
        check(entry, 'module "a";\nload "escape";\n', "Module outside search root")
