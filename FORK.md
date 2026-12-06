# Maintaining this fork

This is a fork of [GNOME Ptyxis](https://gitlab.gnome.org/chergert/ptyxis).
It is **never merged back upstream**; it periodically takes upstream updates and
keeps a small set of local changes on top.

The fork is set up so that an upstream update is a clean fast-forward instead of
a conflict-prone merge.

## How it is laid out

The tracked source tree is kept **identical to upstream**. All local changes are
carried in two patches that are applied at build time by `flake.nix`:

| Patch | Applies to | Contains |
| --- | --- | --- |
| `nix/vte.patch` | VTE (`vte-gtk4`) | OSC 52 clipboard + iTerm2 / Kitty inline images |
| `nix/ptyxis.patch` | Ptyxis (`src/`) | key remaps, close-dialog `y`/`n` shortcut, compact header/tab CSS |

Everything else the fork adds is fork-only and never touched by upstream:

- `flake.nix` / `flake.lock` — the build
- `nix/*.patch` — the local changes
- `docs/`, `scripts/` — protocol specs and end-to-end harnesses
- `FORK.md` — this file

Because `src/` always tracks upstream, `git merge upstream/main` only ever has
to reconcile the fork-only files above, which upstream does not modify. If a
patch touches a line upstream changed, `git merge` still succeeds — the failure
shows up as a patch-apply error in `nix build`, and you fix just that patch.

## Updating from upstream

```sh
./scripts/update-upstream.sh
```

The script fetches upstream, fast-forwards/merges it, verifies `nix/ptyxis.patch`
still applies, and builds. To do it by hand:

```sh
git fetch upstream
git merge upstream/main            # normally a clean fast-forward or merge
nix build .# -L                    # fails loudly if a patch no longer applies
```

If `nix/ptyxis.patch` (or `nix/vte.patch`) fails to apply, open the patch, find
the hunk with the new upstream line, and update the context/markers. Keep the
patches as small and as close to existing code as possible so they survive
upstream churn.

## Dependencies

Upstream `main` moves faster than distros. The flake pins what is needed so the
build stays reproducible:

- **libdex**: upstream requires `>= 1.3`, which is not in nixpkgs yet, so the
  flake builds `1.3.alpha` from source (see `commonOverlays` in `flake.nix`).
- **glib**: upstream `main` requires `>= 2.90`; `flake.lock` tracks a nixpkgs
  new enough to provide it.
- **VTE**: the `nix/vte.patch` is written against the VTE version in the pinned
  nixpkgs. If nixpkgs bumps VTE, re-check the patch.

## Getting the `upstream` remote

The fork's `origin` is `github:MagicBOTAlex/ptyxis-extended`. Upstream is a
separate remote:

```sh
git remote add upstream https://gitlab.gnome.org/chergert/ptyxis.git
```
