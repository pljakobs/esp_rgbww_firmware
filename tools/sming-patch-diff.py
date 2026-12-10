#!/usr/bin/env python3
"""Generate individually anchored hunks so adjacent patches stay independent."""

import difflib
from pathlib import Path
import subprocess
import sys


def patch_diff(directory, name, files):
    after = name == "sming-dispatch-instrumentation.patch"
    output = []
    for file in files:
        original = subprocess.run(
            ["git", "-C", directory, "show", f":{file}"],
            check=True, capture_output=True, text=True,
        ).stdout.splitlines(keepends=True)
        modified = (Path(directory) / file).read_text().splitlines(keepends=True)
        if original == modified:
            continue
        output.extend([f"diff --git a/{file} b/{file}\n", f"--- a/{file}\n", f"+++ b/{file}\n"])
        operations = difflib.SequenceMatcher(None, original, modified, autojunk=False).get_opcodes()
        for index, (tag, start, end, new_start, new_end) in enumerate(operations):
            if tag == "equal":
                continue
            lines = ["-" + line for line in original[start:end]]
            lines.extend("+" + line for line in modified[new_start:new_end])
            # Anchor opposite sides of adjacent insertions. --unidiff-zero
            # permits one-sided context but still verifies every context line.
            use_after = after if 0 < index < len(operations) - 1 else index == 0
            neighbor_index = index + 1 if use_after else index - 1
            if not 0 <= neighbor_index < len(operations) or operations[neighbor_index][0] != "equal":
                raise ValueError(f"{file}: no unchanged line to anchor the hunk")
            neighbor = operations[neighbor_index]
            available = neighbor[2] - neighbor[1]
            for count in range(1, available + 1):
                context = original[end:end + count] if use_after else original[start - count:start]
                if "".join(original).count("".join(context)) == 1:
                    break
            if use_after:
                lines.extend(" " + line for line in context)
                end += count
                new_end += count
            else:
                start -= count
                new_start -= count
                lines[:0] = [" " + line for line in context]
            old_count, new_count = end - start, new_end - new_start
            old_line = start + 1 if old_count else start
            new_line = new_start + 1 if new_count else new_start
            output.append(f"@@ -{old_line},{old_count} +{new_line},{new_count} @@\n")
            output.extend(lines)
    if not output:
        raise ValueError("no changes to refresh")
    return "".join(output)


if __name__ == "__main__":
    sys.stdout.write(patch_diff(sys.argv[1], sys.argv[2], sys.argv[3:]))
