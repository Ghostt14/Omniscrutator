#!/bin/bash
# Prints GitHub release notes for one version from changelog/<version>.md: the
# summary, then the body without frontmatter or Icon: and Media: lines, which
# point at files the release page can't show.
set -euo pipefail
if [[ $# -ne 1 ]]; then
    echo "Usage: $0 <version>" >&2
    exit 2
fi
file="$(dirname "$0")/../../changelog/$1.md"
if [[ ! -f "$file" ]]; then
    echo "Missing changelog/$1.md." >&2
    exit 1
fi
awk '
    NR == 1 && $0 == "---" { front = 1; next }
    front && $0 == "---" { front = 0; if (summary != "") print summary "\n"; next }
    front { if (sub(/^summary:[ \t]*/, "")) summary = $0; next }
    /^(Icon|Media):/ { next }
    { print }
' "$file" | cat -s
