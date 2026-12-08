#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Daniel Gardiner d/b/a FractalSQLabs
#
# install_mdb_macos.sh -- put one MariaDB major on a macOS runner, and say
# where it is.
#
# usage: install_mdb_macos.sh MAJOR
#
# Homebrew is the usual source, but it retires a formula once the product
# reaches its upstream end of life: mariadb@10.6 was deprecated on
# 2026-06-01, and a year later -- when the formula is disabled --
# `brew install mariadb@10.6` fails outright. MariaDB itself publishes no
# macOS binaries to fall back on (its archive carries the Linux tarballs
# only), so the fallback is the formula's own Homebrew bottle: the same
# build Homebrew would have poured, fetched from the bottle archive.
#
# The bottle is per-architecture and per-macOS, so the runner's own
# platform picks the file. It unpacks into Homebrew's Cellar layout --
# mariadb@<major>/<version>/ -- which is where its binaries expect to
# live, so nothing has to be relocated.
#
# Exports, for the later steps of the job (via $GITHUB_ENV, which does not
# reach the step that calls this script):
#   MDB_BINDIR   the major's bin/ directory
#
# Environment:
#   MDB_MAJOR    the major to install          (required; also $1)

set -euo pipefail

MDB_MAJOR="${MDB_MAJOR:-${1:-}}"
if [[ -z "$MDB_MAJOR" ]]; then
  echo "ERROR: install_mdb_macos.sh needs a MariaDB major." >&2
  exit 2
fi

FORMULA="mariadb@${MDB_MAJOR}"

# The bottle for a retired major, pinned here: URL, checksum and version.
# Homebrew removes a retired formula from its repository a year after
# disabling it, and a formula that falls out of the supported-version
# count can go sooner, so the formula JSON is not always there to ask.
# These are the bottles Homebrew published for each major, for Apple
# Silicon on macOS 15 and later.
pinned_bottle() {
  case "$1" in
    10.6)
      echo "https://ghcr.io/v2/homebrew/core/mariadb/10.6/blobs/sha256:bdfd99a99b97605f6c16f2a98e4923845f4d4aedd901a63426d248da5df2b9f3 bdfd99a99b97605f6c16f2a98e4923845f4d4aedd901a63426d248da5df2b9f3 10.6.28"
      ;;
    10.11)
      echo "https://ghcr.io/v2/homebrew/core/mariadb/10.11/blobs/sha256:2c47db682699f6444df0986ce90671f16f1674ae69f675e798b6aa3b8cb1f0c7 2c47db682699f6444df0986ce90671f16f1674ae69f675e798b6aa3b8cb1f0c7 10.11.20"
      ;;
    11.4)
      echo "https://ghcr.io/v2/homebrew/core/mariadb/11.4/blobs/sha256:a2ab3ccb6e557f21d17c091794805893bd03f3118b4701bb35145aef544768d8 a2ab3ccb6e557f21d17c091794805893bd03f3118b4701bb35145aef544768d8 11.4.14"
      ;;
    12.3)
      echo "https://ghcr.io/v2/homebrew/core/mariadb/12.3/blobs/sha256:cd127fa080e8ff4e48364805926ee66eae1d303981abcc5bf5092ee3b7ffa898 cd127fa080e8ff4e48364805926ee66eae1d303981abcc5bf5092ee3b7ffa898 12.3.4"
      ;;
    *) return 1 ;;
  esac
}

# ---- Homebrew first. A disabled formula exits non-zero, so the failure is
# caught here rather than being fatal.
if brew install "${FORMULA}" 2>/dev/null; then
  prefix="$(brew --prefix "${FORMULA}")"
  echo "MDB_BINDIR=${prefix}/bin" >> "$GITHUB_ENV"
  echo "install_mdb_macos: MariaDB ${MDB_MAJOR} from Homebrew (${prefix})"
  exit 0
fi

echo "install_mdb_macos: Homebrew has no installable ${FORMULA} (disabled or unavailable); using its bottle."

runner_arch="$(uname -m)"
runner_macos="$(sw_vers -productVersion 2>/dev/null | cut -d. -f1 || true)"
[[ -n "${runner_macos}" ]] || runner_macos=0

# ---- The formula's bottle.
#
# The formula JSON names the bottle file for each platform, with its URL
# and checksum -- the same document Homebrew itself reads. It is the
# better source when the formula is still there, because it carries the
# latest patch release.
bottle_info=""
api="https://formulae.brew.sh/api/formula/${FORMULA}.json"
if formula_json="$(curl -fsSL --retry 3 --retry-delay 5 --max-time 120 "${api}" 2>/dev/null)"; then
  echo "install_mdb_macos: fetching ${api}"
  # A bottle names the macOS release it was built for, and it runs on that
  # release and later, so the newest one the runner can take is the right
  # choice.
  bottle_info="$(printf '%s' "${formula_json}" | python3 -c '
import json, sys

d = json.load(sys.stdin)
files = (d.get("bottle", {}).get("stable", {}) or {}).get("files", {}) or {}

# the macOS release each bottle tag was built for
tags = {"sonoma": 14, "sequoia": 15, "tahoe": 26, "golden_gate": 27}

arch, want = sys.argv[1], int(sys.argv[2])
best = None
for tag, info in files.items():
    kind, _, name = tag.partition("_")
    if kind != arch or name not in tags:
        continue
    if tags[name] > want:
        continue                      # built for a newer macOS than this runner
    url = info.get("url")
    sha = info.get("sha256")
    if not url or not sha:
        continue
    if best is None or tags[name] > best[0]:
        best = (tags[name], name, url, sha)

if best is None:
    sys.exit("no Homebrew bottle for " + arch + " on macOS " + str(want))

print(best[2], best[3], d.get("versions", {}).get("stable", ""))
' "${runner_arch}" "${runner_macos}" 2>/dev/null || true)"
fi

if [[ -z "${bottle_info}" ]]; then
  echo "install_mdb_macos: using the pinned ${FORMULA} bottle"
  bottle_info="$(pinned_bottle "${MDB_MAJOR}")" || {
    echo "ERROR: no Homebrew bottle is known for MariaDB ${MDB_MAJOR} on macOS." >&2
    echo "       Homebrew has retired the formula and no bottle is pinned for" >&2
    echo "       it here; there is no other macOS source for MariaDB, because" >&2
    echo "       upstream publishes the Linux tarballs only." >&2
    exit 1
  }
fi

read -r bottle_url bottle_sha256 bottle_version <<<"${bottle_info}"

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
bottle="${work}/mariadb-${MDB_MAJOR}.bottle.tar.gz"

echo "install_mdb_macos: fetching ${bottle_url}"
# ghcr.io takes an anonymous pull token, which is the same one Homebrew
# itself uses for its own downloads.
curl -fsSL --retry 3 --retry-delay 5 -H "Authorization: Bearer QQ==" \
    -o "${bottle}" "${bottle_url}"

# The checksum is the one Homebrew publishes for the bottle.
actual_sha256="$(shasum -a 256 "${bottle}" | awk '{print $1}')"
if [[ "${actual_sha256}" != "${bottle_sha256}" ]]; then
  echo "ERROR: the ${FORMULA} bottle does not match its published checksum." >&2
  echo "       expected ${bottle_sha256}" >&2
  echo "       got      ${actual_sha256}" >&2
  exit 1
fi

# The archive is rooted at <formula>/<version>/ -- the Cellar layout --
# and the binaries carry that path inside them, so the keg has to end up
# in the Cellar exactly where Homebrew would have put it. Unpack it aside
# and move the keg into place, so the shape of the archive does not
# matter.
mkdir -p "${work}/unpacked"
tar -xzf "${bottle}" -C "${work}/unpacked"

keg="$(dirname "$(dirname "$(find "${work}/unpacked" -type f -name mariadbd -print -quit 2>/dev/null)")")"
if [[ -z "${keg}" || ! -x "${keg}/bin/mariadbd" ]]; then
  echo "ERROR: the ${FORMULA} bottle did not unpack into a usable MariaDB." >&2
  exit 1
fi

target="$(brew --cellar)/mariadb@${MDB_MAJOR}/${bottle_version}"
mkdir -p "$(dirname "${target}")"
rm -rf "${target}"
mv "${keg}" "${target}"

echo "MDB_BINDIR=${target}/bin" >> "$GITHUB_ENV"
echo "install_mdb_macos: MariaDB ${MDB_MAJOR} from the Homebrew bottle (${target})"
