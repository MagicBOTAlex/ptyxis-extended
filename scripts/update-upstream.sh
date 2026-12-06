#!/usr/bin/env bash
#
# Update this fork to the latest upstream GNOME Ptyxis.
#
# The fork keeps its tracked source tree identical to upstream and holds all
# local changes in nix/*.patch (applied at build time), so this is normally a
# clean fast-forward. If an upstream change collides with a patch, the build
# step reports which patch no longer applies; fix that patch and re-run.
#
# SPDX-License-Identifier: GPL-3.0-or-later

set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"

if ! git remote get-url upstream >/dev/null 2>&1; then
  echo "adding upstream remote"
  git remote add upstream https://gitlab.gnome.org/chergert/ptyxis.git
fi

echo "== fetching upstream =="
git fetch upstream

echo "== merging upstream/main =="
if git merge-base --is-ancestor upstream/main HEAD; then
  echo "already up to date"
else
  # Prefer a fast-forward; fall back to a merge when the histories differ.
  git merge --ff-only upstream/main ||
    git merge --no-edit upstream/main
fi

echo "== checking fork patches apply to the current tree =="
for patch in nix/ptyxis.patch; do
  if git apply --check "$patch"; then
    echo "ok: $patch"
  else
    echo "FAIL: $patch no longer applies; rebase it onto the new upstream tree" >&2
    exit 1
  fi
done
# nix/vte.patch targets VTE, not this tree, so it is only validated by the build.

echo "== building =="
nix build .# -L

echo "done"
