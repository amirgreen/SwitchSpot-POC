# Repository Publishing Checklist

Use this checklist before making the repository public or sharing it with anyone else.

## Clean generated files

```bash
./scripts/prepare_public_tree.sh
./scripts/check_public_readiness.sh
```

Confirm that generated outputs are gone:

```bash
git status --short
```

## Do not publish

- Built homebrew binaries: `*.nro`, `*.elf`, `*.nacp`.
- Build directory: `build/`.
- Runtime logs: `*.log`, `logs/`.
- Credentials, tokens, cookies, packet captures, or local authentication state.
- Local IDE settings.
- Temporary `.diff` / `.patch` files from debugging sessions.

## Check tracked files

```bash
git ls-files | grep -Ei '(^build/|\.nro$|\.elf$|\.nacp$|\.log$|credentials|token|secret|\.diff$|\.patch$)'
```

This command should print nothing.

## Check commit history

If generated files were already pushed, removing them from the latest commit is not enough. They may still exist in repository history.

For a newly created repository, the cleanest fix is usually to recreate the public repository or force-push a clean orphan branch after verifying the tree.
