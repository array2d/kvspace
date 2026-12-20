#!/usr/bin/env python3
import re
import sys
from pathlib import Path

FILESYSTEM_PATH_PREFIXES = ("/proc/", "/sys/", "/dev/", "/tmp/", "/var/",
                            "/usr/", "/etc/", "/home/")


def check_separator_hardcode(source_dir):
    errors = []
    for path in sorted(Path(source_dir).rglob("*")):
        if path.suffix not in (".c", ".h"):
            continue
        lines = path.read_text(encoding="utf-8").splitlines()
        for number, line in enumerate(lines, 1):
            stripped = line.strip()
            if stripped.startswith("#include"):
                continue
            checked = line.replace('"://"', "")
            if "'/'" in checked or "'\\\\x2f'" in checked.lower():
                errors.append((path, number, "slash character literal", line))
            if re.search(r"\\\\x2[fF]", checked):
                errors.append((path, number, "slash byte escape", line))
            for match in re.finditer(r'"(?:[^"\\\\]|\\\\.)*"', checked):
                literal = match.group(0)
                content = literal[1:-1]
                if "//" in content or content == "/":
                    errors.append((path, number, "slash in string literal", line))
                elif content.startswith("/") and not content.startswith(
                        FILESYSTEM_PATH_PREFIXES):
                    errors.append((path, number, "key-like string literal", line))
    return errors


def main(argv):
    if len(argv) != 2:
        print("usage: check_separator_hardcode.py <source-dir>", file=sys.stderr)
        return 2
    errors = check_separator_hardcode(argv[1])
    if not errors:
        print("separator hardcode: none")
        return 0
    for path, number, kind, text in errors:
        print(f"{path}:{number}: {kind}: {text.strip()}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
