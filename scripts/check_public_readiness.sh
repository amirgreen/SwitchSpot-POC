#!/usr/bin/env bash
set -euo pipefail

repo_root="$(git rev-parse --show-toplevel 2>/dev/null || pwd)"
cd "$repo_root"

fail=0

report_matches() {
    local description="$1"
    local matches="$2"
    if [ -n "$matches" ]; then
        echo "[public-check] Found $description:"
        echo "$matches"
        fail=1
    fi
}

workspace_matches=$(find . -path ./.git -prune -o \
    \( -type d \( -name build -o -name logs -o -name f20b_patch -o -name .vscode -o -name .idea \) \
    -o -name '*.nro' -o -name '*.elf' -o -name '*.nacp' -o -name '*.nsp' -o -name '*.nso' -o -name '*.npdm' -o -name '*.map' -o -name '*.lst' \
    -o -name '*.log' -o -name '*.diff' -o -name '*.patch' \
    -o -name 'secrets.h' -o -name '*credentials*.json' -o -name '*.token' -o -name '*.secret' -o -name '*.pem' -o -name '*.key' \) \
    -print)
report_matches "generated/local-only files in the working tree" "$workspace_matches"

if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    tracked_matches=$(git ls-files -- \
        'build' 'build/*' '.vscode' '.vscode/*' '.idea' '.idea/*' 'f20b_patch' 'f20b_patch/*' 'logs' 'logs/*' \
        '*.elf' '*.nro' '*.nacp' '*.nsp' '*.nso' '*.npdm' '*.map' '*.lst' \
        '*.log' '*.diff' '*.patch' \
        'include/secrets.h' '90spot_credentials.json' '*credentials*.json' '*.token' '*.secret' '*.pem' '*.key')
    report_matches "generated/local-only files tracked by Git" "$tracked_matches"
fi

if [ "$fail" -ne 0 ]; then
    echo "[public-check] Not ready yet. Run ./scripts/prepare_public_tree.sh, then review manually."
    exit 1
fi

echo "[public-check] Current working tree passed the common artifact checks. Review git status, staged diff, and repository history before publishing."
