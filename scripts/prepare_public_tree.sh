#!/usr/bin/env bash
set -euo pipefail

repo_root="$(git rev-parse --show-toplevel 2>/dev/null || pwd)"
cd "$repo_root"

if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "[prepare-public] Removing generated/local-only files from Git tracking if needed..."
    git ls-files -z -- \
        'build' 'build/*' '.vscode' '.vscode/*' '.idea' '.idea/*' 'f20b_patch' 'f20b_patch/*' 'logs' 'logs/*' \
        '*.elf' '*.nro' '*.nacp' '*.nsp' '*.nso' '*.npdm' '*.map' '*.lst' \
        '*.log' '*.diff' '*.patch' \
        'include/secrets.h' '90spot_credentials.json' '*credentials*.json' '*.token' '*.secret' '*.pem' '*.key' \
        | xargs -0 -r git rm -r --cached --ignore-unmatch --
fi

echo "[prepare-public] Removing generated/local-only files from the working tree..."
rm -rf build logs f20b_patch .vscode .idea
rm -f -- *.elf *.nro *.nacp *.nsp *.nso *.npdm *.map *.lst
rm -f -- *.log *.diff *.patch
rm -f -- include/secrets.h 90spot_credentials.json

find . -path ./.git -prune -o -name '*credentials*.json' -type f -print -exec rm -f -- {} +
find . -path ./.git -prune -o -name '*.token' -type f -print -exec rm -f -- {} +
find . -path ./.git -prune -o -name '*.secret' -type f -print -exec rm -f -- {} +
find . -path ./.git -prune -o -name '*.pem' -type f -print -exec rm -f -- {} +
find . -path ./.git -prune -o -name '*.key' -type f -print -exec rm -f -- {} +

echo "[prepare-public] Done. Review with: git status --short"
