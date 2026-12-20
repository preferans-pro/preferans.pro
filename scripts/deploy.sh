#!/usr/bin/env bash

# SPDX-License-Identifier: AGPL-3.0-only

# One script for everything: build the release here, copy it to the VPS and
# install or update it there (packages, user, nginx, TLS, systemd units).
# The same file runs on the VPS in the "--remote" mode, as the SSH user.
# Routine updates need no root: the services are started and stopped through
# eight exact "sudo -n systemctl start|stop preferans-*.service" rules. The first
# run on a host, an old layout, a missing unit (a service added to this script
# since), or --provision runs this whole script once under interactive sudo
# (packages, nginx, TLS, units, sudoers, layout, state).
#
# Notes that matter to operators:
#  * A certificate renewal restarts preferans-server (the game needs the new
#    certificate). The server snapshots live parties and games on stop and
#    restores them on start, so players reconnect automatically without losing
#    their game (same build: no tab reload); nginx is only reloaded.
#  * Ports 80, 443 and 8080 must be reachable (open them in the firewall yourself);
#    8081, 9090 and 9091 stay on the loopback. Old releases and backups are never
#    deleted automatically.
#  * An update restarts the services, saves and restores active parties and
#    games across the restart, and open browser tabs reload onto the new client
#    build and resume playing. A server that could not save them exits with an
#    error: the update goes on and ends with a warning that says so.
#  * Nothing is rolled back automatically: a new server may migrate the
#    database. The offline backup taken before each start is in $base/backups.
#  * The systemd units and the certificate renewal hook are written only under
#    sudo: after an update of this script that changes them, run it once with
#    --provision (a routine update keeps the ones that are installed, and
#    warns when they are not as this script writes them).

set -euo pipefail
# Bash 5.2 would read '&' in a replacement text as the matched text.
shopt -u patsub_replacement 2>/dev/null || true

die() { echo "deploy: $*" >&2; exit 1; }
log() { echo "==> $*" >&2; }

usage() {
    cat <<'EOF'
Usage: scripts/deploy.sh [--provision | --reset | --backup-dir DIR] [--domain HOST]
                         [--email EMAIL] [SSH_DESTINATION [VPS_DEPLOY_DIR]]

Build a WSS release, upload it and install/update it on an Ubuntu 24.04 x86_64
VPS (apt, nginx, certbot, native systemd services). The first run needs sudo
(with a password); later routine runs need no password.
Ports 80, 443 and 8080 must be open in the firewall (not changed here); old
releases and backups are never deleted. Routine updates preserve active games
across the restart and open browser tabs auto-reload onto the new client build.
After a successful preferans.pro deploy, changed public web pages are submitted
to IndexNow (non-fatal).

  SSH_DESTINATION   user@host or an ssh alias (default: $PREFERANS_DEPLOY_SSH)
  VPS_DEPLOY_DIR    absolute path (default: $PREFERANS_DEPLOY_DIR or /srv/preferans)
  --domain HOST     public host name (default: $PREFERANS_PUBLIC_HOST or preferans.pro)
  --email EMAIL     ACME account e-mail; needed only to obtain a new certificate
                    (default: $PREFERANS_ACME_EMAIL)
  --provision       run the one-time system setup again under sudo (packages, nginx,
                    units, sudoers, layout); done automatically when it is missing
  --backup-dir DIR  INITIAL SETUP ONLY (a host with no deployment): upload every
                    DIR/game-YYYYMMDD-HHMMSS.db (validated read-only: SQLite integrity
                    and the Preferans tables; no other .db names, no non-empty -wal or
                    -journal next to them), keep them all in $VPS_DEPLOY_DIR/backups/imported
                    and make the newest one (by the name, not the file time) the active
                    database. Refused on a host that has state, a current release, an
                    active database, imported backups or the services. Not combinable
                    with --reset or --provision. Originals are never changed.
  --reset           ONLY for a dedicated TEST VPS: archive (root-only, in
                    /var/backups/preferans-reset.*) and remove the deployment, its
                    nginx site, the certificates and the ten packages (nginx, certbot,
                    ...), so that the first run can be tested again. Builds and uploads
                    no release; asks for sudo and a typed confirmation; refuses any
                    layout that is not exactly what this script installs.

Other overrides (kept in $VPS_DEPLOY_DIR/deploy.env after the first run, and
refused when they differ afterwards): PREFERANS_DATA_DIR (default
$VPS_DEPLOY_DIR/data), PREFERANS_SERVICE_USER (default: the sudo user).
On the first interactive setup, the VPS prompts privately for an optional
Anthropic API key for Prefbuff. Press Enter to skip. An existing key in
$VPS_DEPLOY_DIR/prefbuff-api-key is never overwritten.
Every run under sudo (the first one, or --provision) also prompts for the
optional Telegram bot token and chat ID of Prefnotify (tools/prefnotify.py),
until $VPS_DEPLOY_DIR/prefnotify.env exists; that file is never overwritten.
Without it preferans-prefnotify is installed but does not run. To change it,
edit the file as the service user (more options of the tool go into its
PREFNOTIFY_OPTIONS line) and run: sudo systemctl restart preferans-prefnotify
EOF
}

# ---------------------------------------------------------------- shared

readonly PORTS=(8080 8081 9090 9091)
readonly SERVICES=(server prefbuff prefadmin prefnotify)
# Not needed by the game: it runs only when its settings exist, and its failure never fails a deployment.
readonly OPTIONAL_SERVICE=prefnotify
readonly RELEASE_RE='^[0-9a-f]{12}-[0-9]{8}T[0-9]{6}Z$'
readonly PATH_RE='^/[a-zA-Z0-9_./-]+$'
readonly DOMAIN_RE='^[a-z0-9]([a-z0-9.-]*[a-z0-9])?\.[a-z]{2,}$'
readonly EMAIL_RE='^[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}$'

# Read-only checker of standalone backups, run with python3 -I -c "$IMPORT_PY" MODE ARGS.
#   snapshot SRC DEST  copy the game-YYYYMMDD-HHMMSS.db files of SRC (no links; no other .db names; no non-empty
#                      -wal/-journal beside them) into the empty DEST, then validate the copies
#   check DIR          DIR holds nothing but such files, all valid
# It prints "sha256 size name" per file, oldest name first (the newest is the last); never any contents.
IMPORT_PY=
read -r -d '' IMPORT_PY <<'PY' || true
import hashlib
import os
import re
import shutil
import sqlite3
import stat
import sys
import urllib.parse
from datetime import datetime

NAME = re.compile(r"game-([0-9]{8}-[0-9]{6})\.db")
TABLES = {"users", "auth_tokens", "friends", "user_games", "seasons", "games", "deals"}


def fail(message):
    sys.exit("deploy: " + message)


def candidates(directory, strict):
    found = []
    for name in sorted(os.listdir(directory)):
        match = NAME.fullmatch(name)
        if match:
            try:
                datetime.strptime(match.group(1), "%Y%m%d-%H%M%S")
            except ValueError:
                fail(name + ": not a valid timestamp")
            if not stat.S_ISREG(os.lstat(os.path.join(directory, name)).st_mode):
                fail(name + " is not a regular file (links are refused)")
            found.append(name)
        elif name.endswith(".db"):
            fail(name + ": a .db file that is not named game-YYYYMMDD-HHMMSS.db")
        elif strict:
            fail("unexpected entry " + name)
    if not found:
        fail("no game-YYYYMMDD-HHMMSS.db file in " + directory)
    for name in found:
        for suffix in ("-wal", "-journal"):
            side = os.path.join(directory, name + suffix)
            if os.path.lexists(side):
                st = os.lstat(side)
                if not stat.S_ISREG(st.st_mode) or st.st_size > 0:
                    fail(name + suffix + " is not empty: close or checkpoint that backup first")
    return found


def check_db(path):
    name = os.path.basename(path)
    with open(path, "rb") as f:
        if f.read(16) != b"SQLite format 3\x00":
            fail(name + " is not an SQLite database")
    uri = "file:" + urllib.parse.quote(os.path.abspath(path)) + "?mode=ro&immutable=1"
    try:
        con = sqlite3.connect(uri, uri=True)
        try:
            if con.execute("PRAGMA integrity_check").fetchall() != [("ok",)]:
                fail(name + " failed the integrity check")
            tables = {row[0] for row in con.execute("SELECT name FROM sqlite_master WHERE type = 'table'")}
            if not TABLES <= tables:
                fail(name + " lacks the tables of a Preferans database")
            if con.execute("PRAGMA user_version").fetchone()[0] < 1:
                fail(name + " has no Preferans schema version")
        finally:
            con.close()
    except sqlite3.Error as error:
        fail(name + ": cannot be read as SQLite (" + str(error) + ")")


def snapshot(src, dest):
    found = candidates(src, False)
    for name in found:
        fd = os.open(os.path.join(src, name), os.O_RDONLY | os.O_NOFOLLOW)
        with os.fdopen(fd, "rb") as fin:
            if not stat.S_ISREG(os.fstat(fin.fileno()).st_mode):
                fail(name + " is not a regular file")
            out = os.open(os.path.join(dest, name), os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
            with os.fdopen(out, "wb") as fout:
                shutil.copyfileobj(fin, fout, 1 << 20)
    return found


def main():
    mode = sys.argv[1]
    if mode == "snapshot":
        directory = sys.argv[3]
        found = snapshot(sys.argv[2], directory)
    elif mode == "check":
        directory = sys.argv[2]
        found = candidates(directory, True)
    else:
        fail("unknown mode")
    for name in found:
        path = os.path.join(directory, name)
        check_db(path)
        digest = hashlib.sha256()
        with open(path, "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                digest.update(chunk)
        print(digest.hexdigest(), os.path.getsize(path), name)


main()
PY
readonly IMPORT_PY

validate_common() {
    [[ $base =~ $PATH_RE && $base != */../* && $base != */.. ]] || die "Invalid deployment directory: $base"
    [[ $domain =~ $DOMAIN_RE ]] || die "Invalid domain: $domain"
    [[ -z $email || $email =~ $EMAIL_RE ]] || die "Invalid e-mail address."
    [[ -z ${PREFERANS_DATA_DIR:-} || ${PREFERANS_DATA_DIR} =~ $PATH_RE ]] || die "Invalid PREFERANS_DATA_DIR."
    [[ -z ${PREFERANS_SERVICE_USER:-} || ${PREFERANS_SERVICE_USER} =~ ^[a-z_][a-z0-9_-]*$ ]] ||
        die "Invalid PREFERANS_SERVICE_USER."
}

# ---------------------------------------------------------------- build host

# The static protoc of the server build: the first prefix of CMAKE_PREFIX_PATH with bin/protoc.
find_protoc() {
    local cache=build-server/CMakeCache.txt list p
    [[ -f $cache ]] || die "$cache is missing; the build did not configure the server."
    list=$(sed -n '/^CMAKE_PREFIX_PATH:/{s/^[^=]*=//p;q}' "$cache")
    local -a prefixes
    IFS=';' read -ra prefixes <<< "$list"
    for p in "${prefixes[@]}"; do
        if [[ -n $p && -x $p/bin/protoc ]]; then
            printf '%s\n' "$p/bin/protoc"
            return
        fi
    done
    die "No bin/protoc in the CMAKE_PREFIX_PATH of $cache."
}

# A pure-Python protobuf runtime with the generated modules, so that the VPS needs no protoc or protobuf package.
make_python_bundle() {
    local out=$1 protoc=$2 tmp=$3
    local src=common/deps/protobuf/src/google/protobuf
    [[ -f common/deps/protobuf/python/google/protobuf/__init__.py ]] ||
        die "The protobuf submodule is not initialized (git submodule update --init --recursive)."
    mkdir -p "$out"
    cp -a common/deps/protobuf/python/google "$out/google"
    find "$out" -type d \( -name __pycache__ -o -name testdata \) -prune -exec rm -rf -- {} +
    find "$out" -type f \( ! -name '*.py' -o -name '*_test.py' \) -delete
    find "$out" -mindepth 1 -type d -empty -delete
    cp common/deps/protobuf/LICENSE "$out/LICENSE"
    "$protoc" -I proto -I common/deps/protobuf/src --python_out="$out" \
        proto/pref.proto proto/admin.proto \
        "$src/cpp_features.proto" "$src/descriptor.proto" "$src/timestamp.proto" "$src/duration.proto"
    "$protoc" -I common/deps/protobuf/src --edition_defaults_out="$tmp/edition-defaults.bin" \
        --edition_defaults_minimum=PROTO2 --edition_defaults_maximum=2026 "$src/descriptor.proto"
    python3 -I - "$tmp/edition-defaults.bin" "$out/google/protobuf/internal/python_edition_defaults.py" <<'PY'
import sys
with open(sys.argv[1], "rb") as f:
    defaults = f.read()
with open(sys.argv[2], "w") as f:
    f.write("_PROTOBUF_INTERNAL_PYTHON_EDITION_DEFAULTS = " + repr(defaults) + "\n")
PY
    [[ -s $out/pref_pb2.py && -s $out/admin_pb2.py && -s $out/google/protobuf/cpp_features_pb2.py ]] ||
        die "The generated Python modules are missing."
}

# The server must be a static x86-64 executable: no interpreter and no shared libraries.
check_static() {
    local bin=$1
    local out
    out=$(readelf -h "$bin")
    [[ $out == *"Advanced Micro Devices X86-64"* ]] || die "$bin is not x86-64."
    out=$(readelf -lW "$bin")
    [[ $out != *INTERP* ]] || die "$bin has PT_INTERP (not static)."
    out=$(readelf -dW "$bin" 2>&1 || true)
    [[ $out != *NEEDED* ]] || die "$bin has DT_NEEDED (not static)."
}

build_archive() {
    local root=$1 work=$2
    cd -- "$root"
    for t in git ssh scp tar readelf python3 sha256sum; do command -v "$t" >/dev/null || die "Missing tool: $t"; done
    # Neither the deploy driver nor its README is part of the release archive.
    if [[ -n $(git status --porcelain --untracked-files=no --ignore-submodules=none -- . \
        ':(exclude)scripts/deploy.sh' ':(exclude)README.md') ]]; then
        die "Commit or set aside tracked changes (other than scripts/deploy.sh and README.md) before building a release."
    fi
    local commit protobuf_commit
    commit=$(git rev-parse HEAD)
    deploy_commit=$commit
    protobuf_commit=$(git rev-parse HEAD:common/deps/protobuf)
    release="${commit:0:12}-$(date -u +%Y%m%dT%H%M%SZ)"

    log "Building the release for $domain (wss)"
    ./build.sh Release "$domain" wss >&2
    [[ -x build-server/bin/server ]] || die "build-server/bin/server is missing."
    [[ -s build-client/bin/index.wasm && -s build-client/bin/index.html ]] || die "The client build is missing."
    check_static build-server/bin/server
    local protoc
    protoc=$(find_protoc)

    local rel=$work/release
    mkdir -p "$rel/client" "$rel/server"
    cp -a build-client/bin/. "$rel/client/"
    install -m 0755 build-server/bin/server "$rel/server/server"
    # The Python tools take the logo, the fonts and the pictures of the bots from the release root.
    git archive "$commit" tools proto client/web/preferans-logo.css client/web/preferans-logo.woff2 \
        client/resources/fonts client/resources/avatars | tar -xf - -C "$rel"
    make_python_bundle "$rel/python" "$protoc" "$work"
    printf '%s\nprotobuf %s\n' "$commit" "$protobuf_commit" > "$rel/RELEASE"
    archive=$work/$release.tar.gz
    tar --owner=0 --group=0 --numeric-owner -C "$rel" -czf "$archive" .
    log "Release $release ($(du -h "$archive" | cut -f1))"
}

# After a production deploy succeeds: notify IndexNow if any public web page changed. Never fails the deploy.
notify_indexnow() {
    local root=$1 prev=$2 cur=$3
    [[ $domain == preferans.pro ]] || return 0
    local -a args=()
    if [[ $prev =~ ^[0-9a-f]{40}$ ]]; then
        args=(--since "$prev" --to "$cur")
    fi
    log "Checking IndexNow"
    if ! python3 "$root/tools/indexnow.py" ${args[@]+"${args[@]}"}; then
        log "Warning: IndexNow notification failed; the release is live. Run manually: python3 tools/indexnow.py${args:+ ${args[*]}}"
    fi
}

# --backup-dir: validates the backups and makes a private snapshot of them in $work (nothing is changed in the
# source directory). Only names and counts are logged.
prepare_backups() {
    local src=$1 names
    command -v python3 >/dev/null || die "python3 is required for --backup-dir."
    [[ -d $src ]] || die "--backup-dir: $src is not a directory."
    snap=$work/import
    mkdir -m 0700 -- "$snap"
    python3 -I -c "$IMPORT_PY" snapshot "$src" "$snap" > "$work/import.manifest" ||
        die "The backups in $src were not accepted; nothing was uploaded."
    names=$(awk '{ printf "%s%s", (NR > 1 ? " " : ""), $3 }' "$work/import.manifest")
    log "Backups to import: $(wc -l < "$work/import.manifest") ($names); the newest, $(awk 'END { print $3 }' "$work/import.manifest"), becomes the active database"
}

# Read-only look at the VPS as the SSH user, before anything is uploaded: this must be an empty host. The root
# step checks it again under the deployment lock.
preflight_import() {
    local rc=0
    log "Checking that $vps has no deployment yet"
    # shellcheck disable=SC2029
    ssh "$vps" "bash -s -- '$base'" <<'EOF' || rc=$?
base=$1
bad=0
# Every existing component of the base path must be a directory this user can search (a dangling or
# inaccessible one is not "missing"); the first missing component ends the walk: an ordinary fresh host.
p= full=1
for c in ${base//\// }; do
    p="$p/$c"
    if [ -e "$p" ]; then
        [ -d "$p" ] && [ -x "$p" ] || { echo "not a searchable directory: $p" >&2; bad=1; full=0; break; }
    elif [ -L "$p" ]; then
        echo "dangling link: $p" >&2; bad=1; full=0; break
    else
        full=0; break
    fi
done
if [ "$full" = 1 ]; then
    [ -L "$base" ] && { echo "$base is a link" >&2; bad=1; }
    for d in data backups releases; do
        if [ -L "$base/$d" ]; then echo "$base/$d is a link" >&2; bad=1
        elif [ -e "$base/$d" ]; then
            [ -d "$base/$d" ] && [ -r "$base/$d" ] && [ -x "$base/$d" ] ||
                { echo "$base/$d is not a readable, searchable directory" >&2; bad=1; }
        fi
    done
fi
for p in "$base/deploy.env" "$base/conf.d/preferans.ini" "$base/releases/current" "$base/data/game.db" "$base/data/game.db-wal" \
    "$base/data/game.db-shm" "$base/data/game.db-journal" "$base/backups/imported" \
    "$base"/backups/.imported.partial.* "$base"/data/.game.db.import.* \
    /etc/systemd/system/preferans-server.service /etc/systemd/system/preferans-prefbuff.service \
    /etc/systemd/system/preferans-prefadmin.service /etc/systemd/system/preferans-prefnotify.service; do
    if [ -e "$p" ] || [ -L "$p" ]; then echo "present: $p" >&2; bad=1; fi
done
# A link left by an interrupted first run, which points at the not yet existing releases/current, is fine.
if [ -L "$base/current" ]; then
    [ "$(readlink -- "$base/current")" = releases/current ] || { echo "present: $base/current" >&2; bad=1; }
elif [ -e "$base/current" ]; then
    echo "present: $base/current" >&2; bad=1
fi
for s in server prefbuff prefadmin prefnotify; do
    if systemctl cat "preferans-$s.service" >/dev/null 2>&1; then echo "known unit: preferans-$s.service" >&2; bad=1; fi
done
exit "$bad"
EOF
    case $rc in
        0) ;;
        1) die "Refusing to import: the host is not fresh or could not be fully read (see above); nothing was uploaded." ;;
        *) die "Could not verify that $vps is fresh (ssh or the check failed, status $rc); nothing was uploaded." ;;
    esac
}

local_main() {
    local positional=()
    domain=${PREFERANS_PUBLIC_HOST:-preferans.pro}
    email=${PREFERANS_ACME_EMAIL:-}
    provision=0 reset=0 backup_dir= backup_given=0 deploy_commit=
    while (( $# )); do
        case $1 in
            -h|--help) usage; exit 0 ;;
            --provision) provision=1 ;;
            --reset) reset=1 ;;
            --backup-dir) (( $# > 1 )) || die "--backup-dir needs a value."; backup_dir=$2 backup_given=1; shift ;;
            --backup-dir=*) backup_dir=${1#*=} backup_given=1 ;;
            --domain) (( $# > 1 )) || die "--domain needs a value."; domain=$2; shift ;;
            --domain=*) domain=${1#*=} ;;
            --email) (( $# > 1 )) || die "--email needs a value."; email=$2; shift ;;
            --email=*) email=${1#*=} ;;
            --) shift; positional+=("$@"); break ;;
            -*) usage >&2; die "Unknown option: $1" ;;
            *) positional+=("$1") ;;
        esac
        shift
    done
    (( ${#positional[@]} <= 2 )) || { usage >&2; exit 2; }
    # An empty value must never fall back to a deployment without the backups.
    (( ! backup_given )) || [[ -n $backup_dir ]] || die "--backup-dir needs a non-empty directory."
    vps=${positional[0]:-${PREFERANS_DEPLOY_SSH:-}}
    base=${positional[1]:-${PREFERANS_DEPLOY_DIR:-/srv/preferans}}
    [[ -n $vps ]] || { usage >&2; exit 2; }
    [[ $vps =~ ^[a-zA-Z0-9_.@-]+$ && $vps != -* ]] || die "Use an SSH user@host or alias."
    (( ! (provision && reset) )) || die "--reset and --provision cannot be combined."
    [[ -z $backup_dir ]] || (( ! provision && ! reset )) || die "--backup-dir cannot be combined with --reset or --provision."
    validate_common
    [[ -z $backup_dir || -z ${PREFERANS_DATA_DIR:-} || $PREFERANS_DATA_DIR == "$base/data" ]] ||
        die "--backup-dir needs the data directory $base/data (PREFERANS_DATA_DIR differs)."

    local root
    root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
    work=$(mktemp -d)
    trap 'rm -rf -- "$work"; [[ -z ${remote_tmp:-} ]] || ssh "$vps" "rm -rf -- $remote_tmp" || true' EXIT
    if [[ -n $backup_dir ]]; then
        prepare_backups "$backup_dir"
        preflight_import
    fi
    (( reset )) || build_archive "$root" "$work"

    log "Uploading to $vps"
    local made prev_commit=
    if (( reset )); then
        made=$(ssh "$vps" 'mktemp -d /tmp/preferans-upload.XXXXXXXXXX')
    else
        local prep
        # shellcheck disable=SC2029
        prep=$(ssh "$vps" "d=\$(mktemp -d /tmp/preferans-upload.XXXXXXXXXX) && printf '%s\n' \"\$d\" && { head -n 1 -- '$base/current/RELEASE' 2>/dev/null || true; }")
        { IFS= read -r made; IFS= read -r prev_commit || true; } <<< "$prep"
    fi
    [[ $made =~ ^/tmp/preferans-upload\.[A-Za-z0-9]{10}$ ]] || die "Unexpected remote temp directory: refusing to use or remove it."
    remote_tmp=$made
    local envs
    if (( reset )); then
        # Reset builds and uploads no release: only this script goes over.
        scp -q -- "$root/scripts/deploy.sh" "$vps:$remote_tmp/"
        envs=(PD_BASE="$base" PD_DOMAIN="$domain" PD_RESET=1)
    else
        scp -q -- "$archive" "$root/scripts/deploy.sh" "$vps:$remote_tmp/"
        envs=(PD_BASE="$base" PD_ARCHIVE="$remote_tmp/$release.tar.gz" PD_RELEASE="$release"
            PD_DOMAIN="$domain" PD_EMAIL="$email" PD_PROVISION="$provision")
    fi
    if [[ -n $backup_dir ]]; then
        # Never part of the release archive: a separate, private directory of the same upload directory.
        log "Uploading $(wc -l < "$work/import.manifest") backups"
        # shellcheck disable=SC2029
        ssh "$vps" "mkdir -m 0700 '$remote_tmp/import'"
        scp -q -- "$snap"/game-*.db "$vps:$remote_tmp/import/"
        scp -q -- "$work/import.manifest" "$vps:$remote_tmp/import.manifest"
        envs+=(PD_IMPORT="$remote_tmp/import")
    fi
    local v
    for v in PREFERANS_DATA_DIR PREFERANS_SERVICE_USER; do
        [[ -z ${!v:-} ]] || envs+=("$v=${!v}")
    done
    local cmd
    cmd=$(printf '%q ' env "${envs[@]}" bash "$remote_tmp/deploy.sh" --remote)
    log "Installing on $vps"
    # shellcheck disable=SC2029
    ssh -t "$vps" "$cmd"
    (( reset )) || notify_indexnow "$root" "$prev_commit" "$deploy_commit"
}

# ---------------------------------------------------------------- VPS

state_file() { printf '%s\n' "$base/deploy.env"; }

# The path and every ancestor: a real path (no symlinks), owned by root, not writable by group or others.
# Everything privileged (state, units, sudo rules, the current link) rests on this.
require_root_path() {
    local p=$1 st
    [[ $(realpath -e -- "$p" 2>/dev/null) == "$p" ]] || die "$p must be a real path without symlinks."
    while :; do
        st=$(stat -c '%u %a' -- "$p")
        [[ ${st% *} == 0 ]] || die "$p must be owned by root (the deployment directory and its parents are trusted)."
        (( (8#${st#* } & 8#022) == 0 )) || die "$p must not be writable by group or others."
        [[ $p == / ]] && return 0
        p=$(dirname -- "$p")
    done
}

state_present() { [[ -e $(state_file) || -L $(state_file) ]]; }

# Strict: a malformed state is an error, never a reason to escalate. An older state without LAYOUT is valid.
load_state() {
    local k v st f=$(state_file) seen=
    S_DOMAIN= S_DATA= S_USER= S_DH= S_INITIALIZED= S_LAYOUT=
    [[ -f $f && ! -L $f ]] || die "$f must be a regular file (not a symlink)."
    st=$(stat -c '%u %a' -- "$f")
    [[ ${st% *} == 0 ]] && (( (8#${st#* } & 8#022) == 0 )) || die "$f must be owned by root and not writable by others."
    while IFS='=' read -r k v; do
        [[ $seen != *" $k "* ]] || die "$f repeats $k."
        seen+=" $k "
        case $k in
            DOMAIN) S_DOMAIN=$v ;;
            DATA) S_DATA=$v ;;
            SERVICE_USER) S_USER=$v ;;
            DH) S_DH=$v ;;
            INITIALIZED) S_INITIALIZED=$v ;;
            LAYOUT) S_LAYOUT=$v ;;
            *) die "$f has an unknown line." ;;
        esac
    done < "$f"
    [[ $S_DOMAIN =~ $DOMAIN_RE && $S_DATA =~ $PATH_RE && $S_DH =~ $PATH_RE && $S_USER =~ ^[a-z_][a-z0-9_-]*$ &&
        $S_INITIALIZED =~ ^[01]$ && ( -z $S_LAYOUT || $S_LAYOUT == 2 ) ]] || die "$f is incomplete or invalid."
    [[ $S_LAYOUT != 2 || $S_INITIALIZED == 1 ]] || die "$f claims a ready layout before initialization."
}

# Root only: write_state INITIALIZED LAYOUT. LAYOUT=2 (ready for routine runs) is set only after an activation.
write_state() {
    local tmp
    tmp=$(mktemp "$base/.deploy.env.XXXXXX")
    printf 'DOMAIN=%s\nDATA=%s\nSERVICE_USER=%s\nDH=%s\nINITIALIZED=%s\nLAYOUT=%s\n' \
        "$domain" "$data" "$user" "$dh" "$1" "$2" > "$tmp"
    chmod 0644 "$tmp"
    mv -T -- "$tmp" "$(state_file)"
}

host_checks() {
    # shellcheck disable=SC1091
    . /etc/os-release
    [[ ${ID:-} == ubuntu && ${VERSION_ID:-} == 24.04 ]] || die "Ubuntu 24.04 is required."
    [[ $(uname -m) == x86_64 ]] || die "An x86_64 host is required."
    [[ -d /run/systemd/system ]] || die "systemd is required."
}

ensure_packages() {
    local missing=() p
    for p in nginx certbot openssl python3 sqlite3 curl iproute2 ca-certificates util-linux sudo; do
        [[ $(dpkg-query -W -f='${db:Status-Status}' "$p" 2>/dev/null) == installed ]] || missing+=("$p")
    done
    (( ${#missing[@]} )) || return 0
    log "Installing packages: ${missing[*]}"
    DEBIAN_FRONTEND=noninteractive apt-get update -qq
    DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends "${missing[@]}"
}

# The local addresses listening on a TCP port; fails when ss itself fails (no output means no listener).
port_lines() {
    local out
    out=$(ss -H -ltn) || return 1
    awk -v p="$1" '{ n = split($4, a, ":"); if (a[n] == p) print $4 }' <<< "$out"
}

ports_free() {
    local p lines busy=0
    command -v ss >/dev/null || die "ss (iproute2) is missing."
    for p in "${PORTS[@]}"; do
        lines=$(port_lines "$p") || die "Cannot list the listening sockets (ss failed)."
        if [[ -n $lines ]]; then echo "Port $p is already in use ($lines)." >&2; busy=1; fi
    done
    (( ! busy ))
}

# Determine whether this is a new installation or an update to a native deployment.
detect_install() {
    S_INITIALIZED= S_LAYOUT=
    if state_present; then
        kind=native
        load_state
        [[ $S_DOMAIN == "$domain" ]] || die "This install serves $S_DOMAIN, not $domain; the domain is not switched."
        data=$S_DATA user=$S_USER dh=$S_DH
        [[ -z ${PREFERANS_DATA_DIR:-} || $PREFERANS_DATA_DIR == "$data" ]] ||
            die "Data directory is $data; refusing to switch to $PREFERANS_DATA_DIR."
        [[ -z ${PREFERANS_SERVICE_USER:-} || $PREFERANS_SERVICE_USER == "$user" ]] ||
            die "Service user is $user; refusing to switch to $PREFERANS_SERVICE_USER."
    elif [[ -e /etc/systemd/system/preferans-server.service ]]; then
        die "preferans-server.service exists but $(state_file) does not; refusing to guess."
    elif [[ -f $base/conf.d/preferans.ini ||
        ( ( -e $base/current || -L $base/current ) && $(readlink -- "$base/current" 2>/dev/null) != releases/current ) ]]; then
        die "Found an existing deployment in $base without $(state_file); refusing to treat it as a fresh install."
    else
        kind=fresh
        data=${PREFERANS_DATA_DIR:-$base/data}
        if [[ -n ${PREFERANS_SERVICE_USER:-} ]]; then user=$PREFERANS_SERVICE_USER
        elif [[ -f $data/game.db && $(stat -c %U "$data/game.db") != root ]]; then user=$(stat -c %U "$data/game.db")
        elif [[ -n ${SUDO_USER:-} && $SUDO_USER != root ]]; then user=$SUDO_USER
        else user=preferans
        fi
        if [[ -f $data/certs/ssl-dhparams.pem ]]; then dh=$data/certs/ssl-dhparams.pem
        else dh=/etc/letsencrypt/ssl-dhparams.pem
        fi
    fi
    [[ $user != root && $user =~ ^[a-z_][a-z0-9_-]*$ && $data =~ $PATH_RE && $data != */../* ]] || die "Invalid service user or data directory."
    allow_new_db=0
    if [[ $kind == fresh || ( $kind == native && $S_INITIALIZED == 0 ) ]]; then allow_new_db=1; fi
    db=$data/game.db
}

ensure_user() {
    if ! id -u "$user" >/dev/null 2>&1; then
        log "Creating the system user $user"
        useradd --system --home-dir "$base" --no-create-home --shell /usr/sbin/nologin "$user"
    fi
    (( $(id -u "$user") != 0 )) || die "The service user must not be root."
    [[ -d $base/releases ]] || install -d -o "$user" -m 0755 "$base/releases"
    [[ -d $base/acme ]] || install -d -m 0755 "$base/acme"
    [[ -d $data ]] || install -d -o "$user" -m 0750 "$data"
    [[ -d $base/backups ]] || install -d -o "$user" -m 0700 "$base/backups"
    # An existing secret is never changed: it must already be right.
    local key
    for key in "$base/prefbuff-api-key" "$base/prefnotify.env"; do
        if [[ -e $key || -L $key ]]; then
            [[ -f $key && ! -L $key && $(stat -c '%a %U' -- "$key") == "600 $user" ]] ||
                die "$key must be a regular file (not a symlink) with mode 0600 owned by $user; fix it and rerun."
        fi
    done
}

# First setup only. Read the secret from the VPS terminal, not the command
# line, environment, or deployment archive. The subshell keeps tracing off
# while the key is in memory.
prompt_prefbuff_key() (
    set +x
    file=$base/prefbuff-api-key
    if [[ -e $file || -L $file || ! -t 0 ]]; then return 0; fi

    key=
    if ! IFS= read -r -s -p 'Anthropic API key for Prefbuff (Enter to skip): ' key < /dev/tty; then
        printf '\n' >&2
        die "Could not read the optional Prefbuff API key."
    fi
    printf '\n' >&2
    [[ -n $key ]] || return 0
    [[ $key != *[[:space:][:cntrl:]]* ]] || die "The Prefbuff API key must be one line without whitespace."

    umask 077
    tmp=$(mktemp "$base/.prefbuff-api-key.XXXXXX")
    trap 'rm -f -- "$tmp"' EXIT
    printf '%s\n' "$key" > "$tmp"
    unset key
    chown -- "$user" "$tmp"
    ln -T -- "$tmp" "$file" || die "$file could not be created without replacing an existing file."
    log "Saved the optional Prefbuff API key to $file"
)

# Every run as root, until the file exists. The bot and the chat that Prefnotify writes to are read from the
# VPS terminal, as the key above; without them the unit is installed but does not run (ConditionPathExists).
# systemd reads the file (EnvironmentFile), so the values are checked to need no quoting there.
prompt_prefnotify() (
    set +x
    file=$base/prefnotify.env
    if [[ -e $file || -L $file || ! -t 0 ]]; then return 0; fi

    token= chat=
    if ! IFS= read -r -s -p 'Telegram bot token for Prefnotify (Enter to skip): ' token < /dev/tty; then
        printf '\n' >&2
        die "Could not read the optional Telegram bot token."
    fi
    printf '\n' >&2
    [[ -n $token ]] || return 0
    [[ $token =~ ^[0-9]+:[A-Za-z0-9_-]+$ ]] || die "That is not a Telegram bot token (<digits>:<letters, digits, _ or ->)."
    IFS= read -r -p 'Telegram chat ID for Prefnotify: ' chat < /dev/tty || die "Could not read the Telegram chat ID."
    [[ $chat =~ ^(-?[0-9]+|@[A-Za-z0-9_]+)$ ]] || die "That is not a Telegram chat ID (a number, or @name of a channel)."

    umask 077
    tmp=$(mktemp "$base/.prefnotify.env.XXXXXX")
    trap 'rm -f -- "$tmp"' EXIT
    printf 'TELEGRAM_BOT_TOKEN=%s\nTELEGRAM_CHAT_ID=%s\nPREFNOTIFY_OPTIONS=\n' "$token" "$chat" > "$tmp"
    unset token
    chown -- "$user" "$tmp"
    ln -T -- "$tmp" "$file" || die "$file could not be created without replacing an existing file."
    log "Saved the Telegram settings of Prefnotify to $file"
)

# Runs a command as the service user: directly in a routine run, through runuser when root.
as_user() {
    if (( EUID == 0 )); then runuser -u "$user" -- "$@"; else "$@"; fi
}

# Root only. The first run of this layout: the service user owns releases/, backups/ and the lock (not
# recursively; existing files stay), and $base/current -> releases/current -> <release id>, where only
# the inner link changes in routine runs.
ensure_layout() {
    local cur=$base/current rel=$base/releases/current target id tmp
    local d lock=$base/deploy.lock
    for d in releases backups; do
        [[ -d $base/$d && ! -L $base/$d ]] || die "$base/$d is not a directory."
        chown -h "$user" "$base/$d"
    done
    if [[ -e $lock || -L $lock ]]; then
        [[ -f $lock && ! -L $lock ]] || die "$lock is not a regular file."
        chown -h "$user" "$lock"
        chmod 0600 "$lock"
    else
        install -m 0600 -o "$user" /dev/null "$lock"
    fi
    [[ ! -e $rel || -L $rel ]] || die "$rel exists and is not a symlink."
    if [[ -L $cur ]]; then
        [[ $(stat -c %u -- "$cur") == 0 ]] || die "$cur must be owned by root."
        target=$(readlink -- "$cur")
        case $target in
            releases/current) ;;
            releases/*)
                id=${target#releases/}
                [[ $id =~ $RELEASE_RE && -d $base/releases/$id ]] || die "$cur points to the unexpected $target."
                if [[ -L $rel ]]; then
                    [[ $(readlink -- "$rel") == "$id" ]] || die "$rel and $cur disagree; fix them by hand."
                else
                    as_user ln -s -- "$id" "$rel"
                fi
                tmp=$base/.current.$$
                ln -s -- releases/current "$tmp"
                mv -T -- "$tmp" "$cur"
                log "Converted $cur to releases/current -> $id"
                ;;
            *) die "$cur points to the unexpected $target." ;;
        esac
    elif [[ -e $cur ]]; then
        die "$cur exists and is not a symlink."
    else
        ln -s -- releases/current "$cur"
    fi
}

# The only sudo rules routine runs get: start and stop of the units, nothing else. Written next to the
# final name under a dot name (sudo ignores those), checked by visudo, then renamed into place atomically.
install_sudoers() {
    local tmp s cmds=() file=/etc/sudoers.d/preferans-deploy mark="# Managed by scripts/deploy.sh."
    [[ $user =~ ^[a-z_][a-z0-9_-]*$ && $user != root ]] || die "Unsupported service user name for a sudo rule: $user"
    if [[ -e $file || -L $file ]]; then
        [[ -f $file && ! -L $file ]] && grep -qxF "$mark" "$file" ||
            die "$file exists and is not managed by this script; not touching it."
    fi
    for s in "${SERVICES[@]}"; do
        cmds+=("/usr/bin/systemctl start preferans-$s.service" "/usr/bin/systemctl stop preferans-$s.service")
    done
    tmp=$(mktemp /etc/sudoers.d/.preferans-deploy.XXXXXX)
    {
        echo "$mark"
        printf '%s ALL=(root) NOPASSWD: %s' "$user" "${cmds[0]}"
        printf ', %s' "${cmds[@]:1}"
        echo
    } > "$tmp"
    chown root:root "$tmp"
    chmod 0440 "$tmp"
    visudo -cf "$tmp" >/dev/null || { rm -f -- "$tmp"; die "The generated sudoers rules are invalid."; }
    mv -T -- "$tmp" "$file"
}

# systemctl start|stop: root directly, otherwise through the exact sudo rules.
svc_ctl() {
    if (( EUID == 0 )); then systemctl "$1" "preferans-$2.service"
    else sudo -n /usr/bin/systemctl "$1" "preferans-$2.service"
    fi
}

# The unit in effect is ours: no drop-ins, the fragment in /etc, the expected non-root user. A passwordless
# start/stop rule is only safe on such a unit.
unit_effective_ok() {
    local s=$1 out frag drops u st
    out=$(systemctl show -p FragmentPath -p DropInPaths -p User "preferans-$s.service" 2>/dev/null) || return 1
    frag=$(sed -n 's/^FragmentPath=//p' <<< "$out")
    drops=$(sed -n 's/^DropInPaths=//p' <<< "$out")
    u=$(sed -n 's/^User=//p' <<< "$out")
    [[ $frag == "/etc/systemd/system/preferans-$s.service" && -z $drops && $u == "$user" && $user != root ]] || return 1
    # The fragment is a real file of root that nobody else can change.
    [[ -f $frag && ! -L $frag ]] || return 1
    st=$(stat -c '%u %a' -- "$frag") || return 1
    [[ ${st% *} == 0 ]] && (( (8#${st#* } & 8#022) == 0 ))
}

# Non-root: everything a routine run relies on is in place; a miss is an error, never a silent sudo.
check_routine() {
    local s a hint="; run ./scripts/deploy.sh --provision" id t lock=$base/deploy.lock
    [[ $(stat -c %u -- "$base/current") == 0 ]] || die "$base/current must be owned by root$hint"
    [[ $(id -un) == "$user" ]] || die "Logged in as $(id -un), but the services run as $user."
    [[ -L $base/current && $(readlink -- "$base/current") == releases/current ]] ||
        die "$base/current is not a link to releases/current$hint"
    id=$(readlink -- "$base/releases/current" 2>/dev/null) || id=
    [[ $id =~ $RELEASE_RE && -d $base/releases/$id ]] || die "$base/releases/current does not name a release$hint"
    for t in releases backups; do
        [[ -d $base/$t && ! -L $base/$t && -O $base/$t && -w $base/$t ]] || die "$base/$t is not usable by $user$hint"
    done
    [[ -f $lock && ! -L $lock && -O $lock && -w $lock ]] || die "$lock is not a regular file of $user$hint"
    [[ -d $data && -w $data ]] || die "$data is not writable by $user$hint"
    for s in "${SERVICES[@]}"; do
        for a in start stop; do
            sudo -n -l /usr/bin/systemctl "$a" "preferans-$s.service" >/dev/null 2>&1 ||
                die "No passwordless sudo for 'systemctl $a preferans-$s.service'$hint"
        done
        unit_effective_ok "$s" || die "preferans-$s.service is not the expected unit (drop-ins, path or user)$hint"
    done
    for t in sqlite3 curl openssl ss python3 flock; do command -v "$t" >/dev/null || die "$t is missing$hint"; done
}

# Takes the persistent lock (a regular file; its inode is never replaced). Root creates it, exclusively, only
# when absent; ensure_layout later hands the same inode to the service user.
take_lock() {
    local lock=$base/deploy.lock
    if (( EUID == 0 )) && [[ ! -e $lock && ! -L $lock ]]; then
        ( set -o noclobber; : > "$lock" ) || die "Cannot create $lock."
        chmod 0600 "$lock"
    fi
    [[ -f $lock && ! -L $lock ]] || die "$lock is not a regular file; run ./scripts/deploy.sh --provision"
    exec 9>>"$lock"
    flock -n 9 || die "Another deployment holds $lock."
}

# A nonempty SQLite file with the tables of the game.
verify_db() {
    [[ -s $db ]] || return 1
    [[ $(head -c 15 "$db") == "SQLite format 3" ]] || die "$db is not an SQLite database."
    as_user test -w "$db" -a -w "$data" || die "$user cannot write $db and $data."
    local version tables
    version=$(as_user sqlite3 -readonly "$db" 'PRAGMA user_version;') || die "Cannot read $db as $user."
    tables=$(as_user sqlite3 -readonly "$db" "SELECT count(*) FROM sqlite_master WHERE type='table' AND name IN
        ('users','auth_tokens','friends','user_games','seasons','games','deals');")
    [[ $version =~ ^[0-9]+$ ]] && (( version >= 1 )) && [[ $tables == 7 ]] ||
        die "$db does not look like a Preferans database (version $version, $tables of 7 tables)."
}

# After the services stopped: a copy through SQLite itself, checked before anything starts.
backup_db() {
    [[ -s $db ]] || return 0
    local dest=$base/backups/game-$release.db
    log "Backing up $db"
    as_user sqlite3 "$db" ".backup '$dest'" || die "Backup failed."
    [[ $(as_user sqlite3 -readonly "$dest" 'PRAGMA integrity_check;') == ok ]] || die "Backup $dest failed its integrity check."
    [[ $(as_user sqlite3 -readonly "$dest" 'SELECT count(*) FROM users;') == \
        $(as_user sqlite3 -readonly "$db" 'SELECT count(*) FROM users;') ]] || die "Backup $dest differs from $db."
}

# Unpacks and checks the release; nothing live is touched.
stage_release() {
    local incoming final=$base/releases/$release
    [[ $release =~ $RELEASE_RE && -f $archive ]] || die "Bad release or archive."
    [[ ! -e $final && ! -L $final ]] || die "$final already exists."
    if (( EUID == 0 )); then
        # Root stages in its own directory and gives only that new directory to the service user; the files
        # are made and changed by the service user (the archive is opened by root and read from stdin).
        incoming=$(mktemp -d "$base/.incoming.XXXXXX")
        chown "$user" "$incoming"
    else
        incoming=$base/releases/.incoming-$release
        rm -rf -- "$incoming"
        mkdir "$incoming"
    fi
    as_user tar -xzf - -C "$incoming" --no-same-owner < "$archive" || die "Cannot unpack the release."
    as_user chmod -R go+rX,go-w "$incoming"
    local f
    for f in client/index.html client/index.js client/index.wasm client/index.data server/server tools/prefdata.py \
        tools/prefbuff/server.py tools/prefadmin/server.py tools/prefnotify.py python/pref_pb2.py python/admin_pb2.py \
        client/web/preferans-logo.css client/web/preferans-logo.woff2 client/resources/fonts/DejaVuSans.ttf \
        tools/prefbuff/cards/favicon.ico; do
        as_user test -s "$incoming/$f" || die "The release lacks $f."
    done
    as_user test -x "$incoming/server/server" || die "server/server is not executable."
    as_user "$incoming/server/server" --help >/dev/null || die "The server binary does not run on this host."
    local gen
    gen=$(mktemp -d)
    (( EUID != 0 )) || chown "$user" "$gen"
    as_user env -i PATH=/nonexistent PREFERANS_PROTOBUF_BUNDLE="$incoming/python" \
        PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION=python PYTHONDONTWRITEBYTECODE=1 \
        /usr/bin/python3 -I -S -c '
import pathlib, sys
sys.path.insert(0, sys.argv[1])
import prefdata
prefdata.load_protos(pathlib.Path(sys.argv[2]), ["pref.proto", "admin.proto"])
' "$incoming/tools" "$gen" || { rm -rf -- "$gen"; die "The Python protobuf bundle does not load."; }
    rm -rf -- "$gen"
    mv -T -- "$incoming" "$final"
}

# Routine publish: only releases/current changes, atomically, as the service user.
publish_release() {
    local rel=$base/releases/current tmp=$base/releases/.current.$$
    [[ ! -e $rel || -L $rel ]] || die "$rel exists and is not a symlink."
    as_user ln -s -- "$release" "$tmp"
    as_user mv -T -- "$tmp" "$rel"
}

# ---- TLS: the certificate, certbot's renewal hook and the DH parameters

ensure_dh() {
    if [[ -f $dh ]]; then
        grep -q 'BEGIN DH PARAMETERS' "$dh" || die "$dh is not a DH parameters file."
        return
    fi
    log "Generating the ffdhe2048 DH parameters in $dh"
    install -d -m 0755 "$(dirname "$dh")"
    openssl genpkey -genparam -algorithm DH -pkeyopt group:ffdhe2048 -out "$dh.tmp"
    chmod 0644 "$dh.tmp"
    mv -T -- "$dh.tmp" "$dh"
}

# The exact first comment of the renewal hook; reset recognizes the hook by this whole line.
hook_line() { printf '# Installed by scripts/deploy.sh. Only the lineage of %s matters here.' "$domain"; }

render_renew_hook() {
    cat <<EOF
#!/bin/sh
$(hook_line)
# Restarting the game server preserves active games across the restart; players reconnect automatically.
[ "\$RENEWED_LINEAGE" = "/etc/letsencrypt/live/$domain" ] || exit 0
# Nobody watches a renewal: what fails is told here (certbot's log) and in the journal, the rest is done all the same,
# and the hook fails at its end, which certbot reports.
status=0
failed() {
    status=1
    echo "\$1" >&2
    logger -t preferans-server -p daemon.err "\$1" 2>/dev/null || true
}
if ! { nginx -t && systemctl reload nginx; }; then
    failed "nginx did not reload for the renewed certificate and serves the one before; see nginx -t and journalctl -u nginx"
fi
# A server that is not running is left as it is: one that was stopped (or that stopped without saving its games, which
# the unit does not start again) stays stopped, and reads the renewed certificate when it is started.
if ! systemctl is-active --quiet preferans-server.service; then
    echo "preferans-server is not running: it is left as it is and reads the renewed certificate when it starts"
    exit \$status
fi
# Stopped and started apart: systemd has the result of the stop only until the unit starts again. A server that could
# not save its games is told, and the next one is started all the same.
if ! systemctl stop preferans-server.service; then
    failed "preferans-server could not be stopped for the renewed certificate: a server that still runs has the one before; see journalctl -u preferans-server"
fi
result=\$(systemctl show -p Result preferans-server.service 2>/dev/null | sed -n 's/^Result=//p')
if [ "\$result" != success ]; then
    failed "preferans-server did not stop cleanly for the renewed certificate (result: \${result:-unknown}): games in progress may not have been handed over to the new server; see journalctl -u preferans-server"
fi
if ! systemctl start preferans-server.service; then
    failed "preferans-server did not start with the renewed certificate; see journalctl -u preferans-server"
fi
exit \$status
EOF
}

install_renew_hook() {
    local hook=/etc/letsencrypt/renewal-hooks/deploy/preferans.sh tmp
    install -d -m 0755 "$(dirname "$hook")"
    tmp=$(mktemp)
    render_renew_hook > "$tmp"
    if ! cmp -s "$tmp" "$hook" 2>/dev/null; then install -m 0755 "$tmp" "$hook"; fi
    rm -f -- "$tmp"
}

# ---- nginx

readonly SITE_MARK='# Managed by scripts/deploy.sh; edit the script, not this file.'

render_site() {
    local mode=$1 tpl
    read -r -d '' tpl <<'EOF' || true
@MARK@
limit_req_zone $binary_remote_addr zone=prefadmin_login:10m rate=10r/m;

server {
    listen 80;
    listen [::]:80;
    server_name @DOMAIN@;

    location ^~ /.well-known/acme-challenge/ {
        root @BASE@/acme;
        default_type text/plain;
    }

    location / {
        return 301 https://@DOMAIN@$request_uri;
    }
}
EOF
    if [[ $mode == full ]]; then
        local ssl
        read -r -d '' ssl <<'EOF' || true

server {
    listen 443 ssl;
    listen [::]:443 ssl;
    server_name @DOMAIN@;
    server_tokens off;

    ssl_certificate /etc/letsencrypt/live/@DOMAIN@/fullchain.pem;
    ssl_certificate_key /etc/letsencrypt/live/@DOMAIN@/privkey.pem;
    ssl_protocols TLSv1.2 TLSv1.3;
    ssl_prefer_server_ciphers off;
    ssl_session_cache shared:preferans_ssl:10m;
    ssl_session_timeout 1d;
    ssl_session_tickets off;
    ssl_dhparam @DH@;

    location = /prefbuff {
        return 301 /prefbuff/;
    }

    location /prefbuff/ {
        add_header X-Robots-Tag "noindex, nofollow" always;
        proxy_pass http://127.0.0.1:8081/;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
    }

    location = /prefadmin {
        return 301 /prefadmin/;
    }

    location = /prefadmin/api/login {
        limit_req zone=prefadmin_login burst=5 nodelay;
        proxy_pass http://127.0.0.1:9091/api/login;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
    }

    location /prefadmin/ {
        proxy_pass http://127.0.0.1:9091/;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
        client_max_body_size 64k;
    }

    location = /prefbuff/favicon.ico {
        alias @BASE@/current/tools/prefbuff/cards/favicon.ico;
        log_not_found off;
        access_log off;
    }

    location /assets/cards/ {
        proxy_pass http://127.0.0.1:8081;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
    }

    location = /favicon.ico {
        alias @BASE@/current/client/favicon.ico;
        log_not_found off;
        access_log off;
    }

    location = /uk/pravyla/ {
        return 301 /ua/rules/;
    }

    location ^~ /uk/ {
        rewrite ^/uk/(.*)$ /ua/$1 permanent;
    }

    location = /og-uk.png {
        return 301 /og-ua.png;
    }

    location ^~ /pravila/ {
        return 301 /ru/rules/;
    }

    location = /rules/ {
        return 301 /ru/rules/;
    }

    # A path that isn't there is a 404, not the game.
    location / {
        alias @BASE@/current/client/;
        index index.html;
        try_files $uri $uri/ =404;
        add_header Cache-Control "no-cache" always;
    }

    error_page 404 /404.html;
    charset utf-8;
    charset_types text/plain text/css application/javascript text/javascript application/xml text/xml;

    gzip on;
    gzip_comp_level 5;
    gzip_min_length 1024;
    gzip_vary on;
    gzip_types text/css application/javascript application/json application/xml text/xml image/svg+xml
               application/wasm application/octet-stream;
}
EOF
        tpl+=$ssl
    fi
    tpl=${tpl//@MARK@/$SITE_MARK}
    tpl=${tpl//@DOMAIN@/$domain}
    tpl=${tpl//@BASE@/$base}
    tpl=${tpl//@DH@/$dh}
    printf '%s\n' "$tpl"
}

reload_nginx() {
    nginx -t >/dev/null 2>&1 || return 1
    if systemctl is-active --quiet nginx; then systemctl reload nginx; else systemctl enable --now nginx; fi
}

apply_site() {
    local mode=$1 site=/etc/nginx/sites-available/preferans.conf tmp old=
    local enabled=/etc/nginx/sites-enabled/preferans.conf
    if [[ -e $site || -L $site ]]; then
        [[ -f $site && ! -L $site ]] && grep -qF "$SITE_MARK" "$site" || die "$site is not managed by this script; not changing it."
    fi
    if [[ -e $enabled || -L $enabled ]]; then
        [[ -L $enabled && $(readlink -- "$enabled") == "$site" ]] || die "$enabled is not our link; not changing it."
    fi
    tmp=$(mktemp)
    render_site "$mode" > "$tmp"
    if cmp -s "$tmp" "$site" 2>/dev/null && [[ -L /etc/nginx/sites-enabled/preferans.conf ]]; then rm -f -- "$tmp"; return; fi
    if [[ -f $site ]]; then old=$(mktemp); cp -p -- "$site" "$old"; fi
    install -m 0644 "$tmp" "$site"
    ln -sf "$site" /etc/nginx/sites-enabled/preferans.conf
    rm -f -- "$tmp"
    if ! reload_nginx; then
        local errors
        errors=$(nginx -t 2>&1 || true)
        if [[ -n $old ]]; then mv -f -- "$old" "$site"; else rm -f -- "$site" /etc/nginx/sites-enabled/preferans.conf; fi
        die "nginx rejected the site, restored the previous one:"$'\n'"$errors"
    fi
    [[ -z $old ]] || rm -f -- "$old"
}

# Keep an existing site that already serves the release; refuse one that does not; otherwise manage our own.
plan_nginx() {
    local site=/etc/nginx/sites-available/preferans.conf dump re=${domain//./\\.}
    dump=$(nginx -T 2>&1) || die "The nginx configuration is invalid; fix it first:"$'\n'"$dump"
    if [[ -f $site ]] && grep -qF "$SITE_MARK" "$site"; then
        nginx_mode=ours
    elif grep -Eq "server_name[^;]*[[:space:]]$re[[:space:];]" <<< "$dump"; then
        grep -qF "$base/current/client" <<< "$dump" ||
            die "nginx already has a site for $domain that does not serve $base/current/client; not overwriting it."
        nginx_mode=keep
    else
        nginx_mode=ours
        [[ ! -e $site && ! -L $site ]] || die "$site exists and is not managed by this script; not overwriting it."
    fi
    cert_dir=/etc/letsencrypt/live/$domain
    have_cert=0
    [[ -r $cert_dir/fullchain.pem && -r $cert_dir/privkey.pem ]] && have_cert=1
    if (( ! have_cert )); then
        [[ $nginx_mode == ours ]] || die "No certificate in $cert_dir and the existing nginx site is not managed here."
        [[ -n $email ]] || die "No certificate for $domain yet; pass --email to obtain one."
    fi
}

ensure_tls_and_site() {
    if [[ $nginx_mode == keep ]]; then
        log "Keeping the existing nginx site"
        nginx -t >/dev/null 2>&1 || die "nginx -t fails."
    elif (( have_cert )); then
        apply_site full
    else
        apply_site http
        log "Requesting a certificate for $domain"
        certbot certonly --cert-name "$domain" --webroot -w "$base/acme" -d "$domain" --email "$email" --agree-tos --no-eff-email \
            --non-interactive >&2 || die "certbot failed (does $domain point to this host and is port 80 open?)."
        [[ -r $cert_dir/fullchain.pem ]] || die "certbot left no certificate in $cert_dir."
        apply_site full
    fi
    install_renew_hook
}

# ---- systemd units

# The game server exits with 3 when it has stopped as it was told to but could not save its games (`ExitNotSaved` in
# server/src/main.cpp): the unit is failed then, which a deployment tells, and is not started again, as a server that
# was stopped is not.
render_unit() {
    local name=$1 tpl
    read -r -d '' tpl <<'EOF' || true
# Managed by scripts/deploy.sh.
[Unit]
Description=Preferans @NAME@
After=network-online.target @AFTER@
Wants=network-online.target
@CONDITION@

[Service]
User=@USER@
WorkingDirectory=@BASE@/current
Environment=PREFERANS_PROTOBUF_BUNDLE=@BASE@/current/python PYTHONDONTWRITEBYTECODE=1 PROTOCOL_BUFFERS_PYTHON_IMPLEMENTATION=python
@EXTRA@
ExecStart=@EXEC@
Restart=on-failure
RestartSec=3
NoNewPrivileges=yes
PrivateTmp=yes
ProtectSystem=strict
ReadWritePaths=@DATA@
ProtectControlGroups=yes
ProtectKernelTunables=yes
RestrictSUIDSGID=yes
LockPersonality=yes

[Install]
WantedBy=multi-user.target
EOF
    local after= extra= exec_start condition=
    case $name in
        server)
            extra="LoadCredential=fullchain.pem:$cert_dir/fullchain.pem
LoadCredential=privkey.pem:$cert_dir/privkey.pem
LoadCredential=ssl-dhparams.pem:$dh
KillSignal=SIGINT
TimeoutStopSec=60
RestartPreventExitStatus=3"
            exec_start="$base/current/server/server 0.0.0.0 8080 $db --threads=1 --admin-port=9090 --cert=%d/fullchain.pem --key=%d/privkey.pem --dh=%d/ssl-dhparams.pem"
            ;;
        prefbuff)
            after=preferans-server.service
            # The optional key is read by the service user, never passed on a command line ($$ is systemd's $).
            # The wrapper only reads the key file when it is readable.
            exec_start="/bin/sh -c 'if [ -r \"\$\$1\" ]; then { IFS= read -r ANTHROPIC_API_KEY || [ -n \"\$\$ANTHROPIC_API_KEY\" ]; } < \"\$\$1\" && export ANTHROPIC_API_KEY; fi; exec /usr/bin/python3 $base/current/tools/prefbuff/server.py $db --host 127.0.0.1 --port 8081' sh $base/prefbuff-api-key"
            ;;
        prefadmin)
            after=preferans-server.service
            exec_start="/usr/bin/python3 $base/current/tools/prefadmin/server.py $db --host 127.0.0.1 --port 9091 --game-server 127.0.0.1:9090"
            ;;
        prefnotify)
            # It runs only with its settings (see prompt_prefnotify), and before the game server, whose start it
            # then tells. systemd reads the file and splits PREFNOTIFY_OPTIONS into the arguments.
            condition="ConditionPathExists=$base/prefnotify.env
Before=preferans-server.service"
            extra="EnvironmentFile=$base/prefnotify.env"
            exec_start="/usr/bin/python3 $base/current/tools/prefnotify.py $db \$PREFNOTIFY_OPTIONS"
            ;;
    esac
    tpl=${tpl//@NAME@/$name}
    tpl=${tpl//@AFTER@/$after}
    tpl=${tpl//@USER@/$user}
    tpl=${tpl//@BASE@/$base}
    tpl=${tpl//@DATA@/$data}
    if [[ -n $extra ]]; then tpl=${tpl//@EXTRA@/$extra}; else tpl=${tpl//@EXTRA@$'\n'/}; fi
    if [[ -n $condition ]]; then tpl=${tpl//@CONDITION@/$condition}; else tpl=${tpl//@CONDITION@$'\n'/}; fi
    tpl=${tpl//@EXEC@/$exec_start}
    printf '%s\n' "$tpl"
}

write_units() {
    local s tmp changed=0 unit
    for s in "${SERVICES[@]}"; do
        unit=/etc/systemd/system/preferans-$s.service
        tmp=$(mktemp)
        render_unit "$s" > "$tmp"
        if ! cmp -s "$tmp" "$unit" 2>/dev/null; then install -m 0644 "$tmp" "$unit"; changed=1; fi
        rm -f -- "$tmp"
    done
    (( ! changed )) || systemctl daemon-reload
    for s in "${SERVICES[@]}"; do systemctl enable "preferans-$s.service" >/dev/null 2>&1; done
}

# A routine run writes nothing as root: the units and the certificate renewal hook stay as the last run under sudo
# wrote them. When this script writes one of them differently by now, the run says so and goes on: a warning,
# repeated at the end. (The arguments are for the tests.)
provision_warning=
check_provisioned() {
    local units=${1:-/etc/systemd/system} hook=${2:-/etc/letsencrypt/renewal-hooks/deploy/preferans.sh}
    local s tmp stale=() cert_dir=${cert_dir:-/etc/letsencrypt/live/$domain}
    tmp=$(mktemp)
    for s in "${SERVICES[@]}"; do
        render_unit "$s" > "$tmp"
        cmp -s "$tmp" "$units/preferans-$s.service" 2>/dev/null || stale+=("preferans-$s.service")
    done
    render_renew_hook > "$tmp"
    cmp -s "$tmp" "$hook" 2>/dev/null || stale+=("the certificate renewal hook")
    rm -f -- "$tmp"
    (( ${#stale[@]} )) || return 0
    local list=${stale[0]} i
    for (( i = 1; i < ${#stale[@]}; i++ )); do list+=", ${stale[i]}"; done
    provision_warning="Warning: not as this script writes them now (or not readable): $list. A routine update changes neither the units nor the hook, so what this release changes in them is not in effect: run ./scripts/deploy.sh --provision once."
    log "$provision_warning"
}

# ---- stop, start, verify

# The game server saves its tables as it stops, for the next one to go on with, and exits with an error when it
# could not (systemd then has the unit as failed). The deployment goes on all the same: the old server is down
# either way and the players need the new one. The warning is repeated at the end, where it is seen.
handoff_warning=
check_server_stop() {
    local out result status
    out=$(systemctl show -p Result -p ExecMainStatus preferans-server.service 2>/dev/null) || out=
    result=$(sed -n 's/^Result=//p' <<< "$out")
    status=$(sed -n 's/^ExecMainStatus=//p' <<< "$out")
    [[ $result != success ]] || return 0
    if [[ -z $result ]]; then
        # no answer is not a clean stop: it is told as what it is
        handoff_warning="Warning: systemd did not tell how preferans-server stopped, so it is not known whether games in progress were handed over to the new server; see journalctl -u preferans-server."
    else
        handoff_warning="Warning: preferans-server did not stop cleanly (result: $result, exit status: ${status:-unknown}), so games in progress may not have been handed over to the new server; see journalctl -u preferans-server."
    fi
    log "$handoff_warning"
}

stop_native() {
    local s
    for s in prefnotify prefadmin prefbuff server; do
        if systemctl is-active --quiet "preferans-$s.service"; then
            log "Stopping preferans-$s"
            svc_ctl stop "$s"
            if [[ $s == server ]]; then check_server_stop; fi
        fi
    done
}

http_code() { curl -sS -o /dev/null -m 20 -w '%{http_code}' "$@" 2>/dev/null || true; }

tls_ok() {
    local out
    out=$(timeout 15 openssl s_client -connect 127.0.0.1:8080 -servername "$domain" </dev/null 2>/dev/null) || true
    [[ $out == *"BEGIN CERTIFICATE"* ]]
}

verify_stack() {
    local deadline=$((SECONDS + 60)) s p ok code a lines
    while :; do
        ok=1
        for s in "${SERVICES[@]}"; do
            [[ $s != "$OPTIONAL_SERVICE" ]] || continue
            systemctl is-failed --quiet "preferans-$s.service" && die "preferans-$s failed; see journalctl -u preferans-$s. No rollback was done."
            systemctl is-active --quiet "preferans-$s.service" || ok=0
        done
        for p in "${PORTS[@]}"; do
            lines=$(port_lines "$p") || die "Cannot list the listening sockets (ss failed)."
            [[ -n $lines ]] || ok=0
        done
        (( ok )) && break
        (( SECONDS < deadline )) || die "The services did not come up within 60 s; see journalctl -u 'preferans-*'. No rollback was done."
        sleep 1
    done
    for p in 8081 9090 9091; do
        lines=$(port_lines "$p") || die "Cannot list the listening sockets (ss failed)."
        for a in $lines; do
            [[ $a == 127.0.0.1:$p ]] || die "Port $p is not private to the loopback ($a)."
        done
    done
    tls_ok || { sleep 3; tls_ok; } || die "The game server does not answer TLS on 8080."
    for p in 8081 9091; do
        code=$(http_code "http://127.0.0.1:$p/")
        [[ $code =~ ^[23] ]] || die "Loopback port $p answered $code."
    done
    local url
    for url in / /index.wasm /prefbuff/ /prefadmin/; do
        code=$(http_code --resolve "$domain:443:127.0.0.1" "https://$domain$url")
        [[ $code =~ ^[23] ]] || die "https://$domain$url answered $code."
    done
}

# A tab that reloads itself for the new release must get the new client, not the one in the cache of the browser: the
# site this script writes says so for every file of the game. A site it only keeps (see plan_nginx) may not. A warning
# at most, repeated at the end: the release is live.
cache_warning=
check_client_caching() {
    local url out status header why=
    for url in / /index.js /index.wasm; do
        # A check that fails isn't a site that lets the client be cached: it is told as what it is, with what curl says
        if ! out=$(curl -sS -I -m 20 --resolve "$domain:443:127.0.0.1" "https://$domain$url" 2>&1); then
            why=${out##*$'\n'}
            why=${why:-curl failed}
        else
            out=$(tr -d '\r' <<< "$out")
            status=$(sed -n '1s/^HTTP[^ ]* \([0-9][0-9]*\).*/\1/p' <<< "$out")
            [[ $status == 200 ]] || why="it answered ${status:-with no status}"
        fi
        if [[ -n $why ]]; then
            cache_warning="Warning: it could not be checked whether https://$domain$url may be cached ($why). A tab that reloads for a new release must get the new client, not the one in the cache of the browser. The release is live."
            log "$cache_warning"
            return 0
        fi
        header=$(sed -n 's/^[Cc]ache-[Cc]ontrol: *//p' <<< "$out" | tail -n 1)
        [[ $header == *no-cache* || $header == *no-store* ]] && continue
        cache_warning="Warning: https://$domain$url is served with '${header:-no Cache-Control}' instead of 'Cache-Control: no-cache', so a tab that reloads for a new release may get the old client from the cache of the browser; add the header to the nginx site."
        log "$cache_warning"
        return 0
    done
}

# The optional service, after everything else is up and checked: a warning at most.
verify_optional() {
    local s=$OPTIONAL_SERVICE
    if [[ ! -e $base/$s.env ]]; then
        log "preferans-$s is installed but not set up ($base/$s.env is missing), so it does not run."
        return 0
    fi
    sleep 2   # a start that fails does so at once
    systemctl is-active --quiet "preferans-$s.service" ||
        log "Warning: preferans-$s is not running; see journalctl -u preferans-$s. The release is live."
}

# The downtime starts here: stop, free ports, verified backup, then (provisioning only) state and units,
# the publish of the release, start and checks. A routine run (routine=1) writes nothing as root.
activate() {
    local s
    if [[ $kind == native ]]; then stop_native; fi
    ports_free || die "Ports are busy after the stop; nothing was started."
    backup_db
    if (( ! routine )); then
        # Valid native state first (not ready): after any failure below, a rerun takes the native path.
        write_state "$([[ $allow_new_db == 1 ]] && echo 0 || echo 1)" ""
    fi
    publish_release
    echo "current -> $(readlink -- "$base/current") -> $(readlink -- "$base/releases/current")" >&2
    if (( ! routine )); then
        write_units
        local u
        for u in "${SERVICES[@]}"; do unit_effective_ok "$u" || die "preferans-$u.service has drop-ins or an unexpected path/user; nothing was started and no sudo rule was installed."; done
        install_sudoers
    fi
    # The optional service first (a unit without its settings starts as a no-op). It tells the stop and the start of
    # the game server also when they were written before it watches (RESTART_WINDOW in tools/prefnotify.py).
    [[ ! -e $base/$OPTIONAL_SERVICE.env ]] || log "Starting preferans-$OPTIONAL_SERVICE"
    svc_ctl start "$OPTIONAL_SERVICE" || log "Warning: preferans-$OPTIONAL_SERVICE did not start."
    for s in "${SERVICES[@]}"; do
        [[ $s != "$OPTIONAL_SERVICE" ]] || continue
        log "Starting preferans-$s"
        svc_ctl start "$s" || die "preferans-$s did not start. No rollback was done; the backup is in $base/backups."
    done
    verify_stack
    verify_db || die "$db is missing or empty after the start."
    check_client_caching
    verify_optional
    if (( ! routine )); then write_state 1 2; fi
}

# ---------------------------------------------------------------- reset (test VPS only)

readonly RESET_PACKAGES=(nginx nginx-common certbot sqlite3 python3-acme python3-certbot python3-configargparse
    python3-josepy python3-parsedatetime python3-rfc3339)
readonly UNIT_MARK='# Managed by scripts/deploy.sh.'

# The names directly inside a directory (none for a missing one).
names_in() {
    [[ -d $1 ]] || return 0
    find "$1" -mindepth 1 -maxdepth 1 -printf '%f\n' | sort
}

# Absent, or a real directory (never a symlink to one).
plain_dir() { [[ ! -e $1 && ! -L $1 ]] || [[ -d $1 && ! -L $1 ]]; }

# only_names DIR ALLOWED...: every entry of DIR is one of the allowed names.
only_names() {
    local dir=$1 n a ok; shift
    while read -r n; do
        [[ -n $n ]] || continue
        ok=0
        for a in "$@"; do [[ $n == "$a" ]] && ok=1; done
        (( ok )) || die "Refusing to reset: unexpected $dir/$n."
    done < <(names_in "$dir")
}

# A regular, non-symlink file whose given line (anywhere, or the first with first=1) is the mark.
managed_file() {
    local f=$1 mark=$2 first=${3:-0}
    [[ -f $f && ! -L $f ]] || return 1
    if (( first )); then [[ $(head -n1 -- "$f") == "$mark" ]]; else grep -qxF -- "$mark" "$f"; fi
}

# The simulated purge of exactly the ten packages must remove only those (shown to the operator).
reset_simulate() {
    local out kind name p ok bad=()
    out=$(LC_ALL=C apt-get -s purge "${RESET_PACKAGES[@]}" 2>&1) || die "apt-get -s purge failed:"$'\n'"$out"
    echo "Simulated: apt-get purge ${RESET_PACKAGES[*]}" >&2
    awk '/^(Purg|Remv) /' <<< "$out" | sed 's/^/    /' >&2
    while read -r kind name _; do
        [[ $kind == Purg || $kind == Remv ]] || continue
        name=${name%%:*}
        ok=0
        for p in "${RESET_PACKAGES[@]}"; do [[ $name == "$p" ]] && ok=1; done
        (( ok )) || bad+=("$name")
    done <<< "$out"
    (( ${#bad[@]} == 0 )) || die "Refusing to reset: the purge would also remove: ${bad[*]}"
}

# Read-only: the host must look exactly like a deployment of this script, or nothing is touched.
reset_checks() {
    local s site=/etc/nginx/sites-available/preferans.conf enabled=/etc/nginx/sites-enabled/preferans.conf
    local le=/etc/letsencrypt unit
    [[ $data == "$base/data" ]] || die "Refusing to reset: the data directory is $data, not $base/data."
    [[ $S_USER != root ]] || die "Refusing to reset: invalid state."
    # nginx: only our managed site (enabled by a link to it) and the default one
    managed_file "$site" "$SITE_MARK" || die "Refusing to reset: $site is missing or not managed by this script."
    [[ -L $enabled && $(readlink -- "$enabled") == "$site" ]] || die "Refusing to reset: $enabled is not the link to $site."
    for s in /etc/nginx/sites-available /etc/nginx/sites-enabled /etc/nginx/conf.d; do
        plain_dir "$s" || die "Refusing to reset: $s is not a plain directory."
    done
    only_names /etc/nginx/sites-available default preferans.conf
    only_names /etc/nginx/sites-enabled default preferans.conf
    [[ -z $(find /etc/nginx/conf.d -maxdepth 1 -name '*.conf' 2>/dev/null) ]] ||
        die "Refusing to reset: /etc/nginx/conf.d has .conf files."
    # certbot: only the lineage of this domain
    [[ -d $le && ! -L $le ]] || die "Refusing to reset: $le is not a plain directory."
    for s in live archive renewal renewal-hooks live/"$domain" archive/"$domain"; do
        plain_dir "$le/$s" || die "Refusing to reset: $le/$s is not a plain directory."
    done
    only_names "$le/live" "$domain" README
    only_names "$le/archive" "$domain"
    only_names "$le/renewal" "$domain.conf"
    # Hooks: only certbot's three directories and our own regular hook file; links and anything else are refused.
    local e
    while IFS='|' read -r e t; do
        case "$e|$t" in
            "deploy|d"|"pre|d"|"post|d"|"deploy/preferans.sh|f") ;;
            *) die "Refusing to reset: unexpected $le/renewal-hooks/$e." ;;
        esac
    done < <(find "$le/renewal-hooks" -mindepth 1 -printf '%P|%y\n' 2>/dev/null)
    if [[ -e $le/renewal-hooks/deploy/preferans.sh || -L $le/renewal-hooks/deploy/preferans.sh ]]; then
        managed_file "$le/renewal-hooks/deploy/preferans.sh" "$(hook_line)" ||
            die "Refusing to reset: the renewal hook is not the one this script installs."
    fi
    # units and sudoers, when present, are ours
    for s in "${SERVICES[@]}"; do
        unit=/etc/systemd/system/preferans-$s.service
        if [[ -e $unit || -L $unit ]]; then
            managed_file "$unit" "$UNIT_MARK" 1 || die "Refusing to reset: $unit is not managed by this script."
        fi
        [[ ! -e $unit.d && ! -L $unit.d ]] || die "Refusing to reset: $unit.d exists."
    done
    if [[ -e /etc/sudoers.d/preferans-deploy || -L /etc/sudoers.d/preferans-deploy ]]; then
        managed_file /etc/sudoers.d/preferans-deploy "$UNIT_MARK" 1 ||
            die "Refusing to reset: /etc/sudoers.d/preferans-deploy is not managed by this script."
    fi
    # room for the archive
    local used avail
    used=$(du -sb -- "$base" "$le" | awk '{ n += $1 } END { print n }') || die "du failed."
    avail=$(df -B1 --output=avail /var/backups | tail -n1 | tr -d ' ') || die "df failed."
    (( avail > used + used / 5 + 104857600 )) || die "Not enough room in /var/backups for the archive."
    reset_simulate
}

reset_main() {
    validate_common
    host_checks
    (( EUID == 0 )) || escalate "Reset needs root"
    [[ $base == /srv/preferans ]] || die "--reset works only on the fixed deployment directory /srv/preferans."
    [[ -d $base ]] || die "$base does not exist; nothing to reset."
    require_root_path "$base"
    require_root_path /etc/letsencrypt
    require_root_path /var/backups
    # The same persistent lock as every deployment (its inode stays); it must already exist.
    [[ -f $base/deploy.lock && ! -L $base/deploy.lock ]] || die "$base/deploy.lock is missing; this is not a deployment of this script."
    take_lock
    detect_install
    [[ $kind == native ]] || die "No native deployment of $domain in $base; nothing to reset."
    reset_checks

    local reply
    {
        echo
        echo "This will DESTROY the deployment of $domain on this host (a dedicated TEST host only):"
        echo "  stop and disable preferans-{server,prefbuff,prefadmin,prefnotify}, nginx and certbot.timer"
        echo "  archive (root-only, /var/backups/preferans-reset.*) and then remove everything in $base"
        echo "    except deploy.lock, /etc/letsencrypt, the units, the nginx site and the sudoers rule"
        echo "  apt-get purge ${RESET_PACKAGES[*]}"
        echo "The archive holds the deployment's data and configuration only, not the purged packages."
    } >&2
    printf 'Type "reset %s" to continue: ' "$domain" >&2
    read -r reply < /dev/tty || die "No terminal to confirm on."
    [[ $reply == "reset $domain" ]] || die "Not confirmed; nothing was changed."

    local arch s unit
    for s in prefnotify prefadmin prefbuff server; do
        unit=/etc/systemd/system/preferans-$s.service
        if [[ -e $unit ]]; then systemctl disable --now "preferans-$s.service"; fi
    done
    systemctl disable --now nginx
    systemctl disable --now certbot.timer
    systemctl stop certbot.service 2>/dev/null || true

    arch=$(mktemp -d /var/backups/preferans-reset.XXXXXXXX)
    chmod 0700 "$arch"
    local paths=("${base#/}" etc/letsencrypt etc/nginx/sites-available/preferans.conf etc/nginx/sites-enabled/preferans.conf)
    for s in "${SERVICES[@]}"; do
        [[ ! -e /etc/systemd/system/preferans-$s.service ]] || paths+=("etc/systemd/system/preferans-$s.service")
    done
    [[ ! -e /etc/sudoers.d/preferans-deploy ]] || paths+=(etc/sudoers.d/preferans-deploy)
    log "Archiving to $arch/reset.tar.gz"
    tar -C / -p --numeric-owner --exclude="${base#/}/deploy.lock" -czf "$arch/reset.tar.gz" "${paths[@]}"
    local listing
    listing=$(tar -tzf "$arch/reset.tar.gz") || die "The archive cannot be read; nothing was removed."
    [[ $listing == *"${base#/}/deploy.env"* && $listing != *"${base#/}/deploy.lock"* && $listing == *etc/letsencrypt/* ]] ||
        die "The archive is incomplete; nothing was removed (it is in $arch)."
    (cd "$arch" && sha256sum reset.tar.gz > reset.tar.gz.sha256)

    log "Removing the deployment"
    find "$base" -mindepth 1 -maxdepth 1 ! -name deploy.lock -exec rm -rf -- {} +
    rm -rf -- /etc/letsencrypt
    rm -f -- /etc/nginx/sites-enabled/preferans.conf /etc/nginx/sites-available/preferans.conf \
        /etc/sudoers.d/preferans-deploy
    for s in "${SERVICES[@]}"; do rm -f -- "/etc/systemd/system/preferans-$s.service"; done
    systemctl daemon-reload
    reset_simulate
    DEBIAN_FRONTEND=noninteractive NEEDRESTART_MODE=l apt-get purge -y "${RESET_PACKAGES[@]}"
    log "Reset done. $arch (root-only) holds the deployment's data and configuration, not the purged packages; $base/deploy.lock is kept."
}

# ---------------------------------------------------------------- import of backups (initial setup only)

# Root, under the lock, before anything is changed: this must still be a host with no deployment, and the
# uploaded set must be exactly the one that was validated (the manifest lists sha256, size and name).
import_recheck() {
    local p s line sha size name f listing expected
    [[ $kind == fresh ]] || die "--backup-dir is only for the initial setup; $base is already installed."
    [[ $data == "$base/data" ]] || die "--backup-dir needs the data directory $base/data, not $data."
    for p in "$base/data" "$base/backups" "$base/releases"; do
        [[ ! -L $p ]] && { [[ ! -e $p ]] || [[ -d $p ]]; } || die "Refusing to import: $p is a link or not a directory."
    done
    for p in "$(state_file)" "$base/releases/current" "$data/game.db" "$data/game.db-wal" "$data/game.db-shm" \
        "$data/game.db-journal" "$base/backups/imported"; do
        [[ ! -e $p && ! -L $p ]] || die "Refusing to import: $p already exists (an existing or partly imported setup)."
    done
    for p in "$base"/backups/.imported.partial.* "$data"/.game.db.import.*; do
        [[ ! -e $p && ! -L $p ]] || die "Refusing to import: $p is left from an interrupted import; remove it (originals are untouched) and rerun."
    done
    if [[ -L $base/current ]]; then
        [[ $(readlink -- "$base/current") == releases/current ]] || die "Refusing to import: $base/current exists."
    else
        [[ ! -e $base/current ]] || die "Refusing to import: $base/current exists."
    fi
    for s in "${SERVICES[@]}"; do
        [[ ! -e /etc/systemd/system/preferans-$s.service && ! -L /etc/systemd/system/preferans-$s.service ]] ||
            die "Refusing to import: preferans-$s.service exists."
    done
    # The uploaded files: a private directory of regular files named exactly as the manifest says.
    [[ -d $import_dir && ! -L $import_dir && -f $import_dir.manifest && ! -L $import_dir.manifest ]] ||
        die "The uploaded backups are missing."
    import_names=() import_hashes=()
    while read -r sha size name line; do
        [[ -z $line && $sha =~ ^[0-9a-f]{64}$ && $size =~ ^[0-9]+$ && $name =~ ^game-[0-9]{8}-[0-9]{6}\.db$ ]] ||
            die "The backup manifest is malformed."
        f=$import_dir/$name
        [[ -f $f && ! -L $f && $(stat -c %s -- "$f") == "$size" && $(sha256sum -- "$f" | cut -d' ' -f1) == "$sha" ]] ||
            die "The uploaded $name does not match its manifest."
        import_names+=("$name") import_hashes+=("$sha")
    done < "$import_dir.manifest"
    (( ${#import_names[@]} )) || die "The backup manifest is empty."
    listing=$(find "$import_dir" -mindepth 1 -maxdepth 1 -printf '%f|%y\n' | sort)
    expected=$(printf '%s|f\n' "${import_names[@]}" | sort)
    [[ $listing == "$expected" ]] || die "The upload directory holds files other than the manifest lists."
    import_newest=$(printf '%s\n' "${import_names[@]}" | sort | tail -n1)
    log "Backups to import: ${#import_names[@]} (${import_names[*]}); newest by name: $import_newest"
}

# Without --backup-dir, a first setup with no active database must not start empty after an interrupted import.
refuse_interrupted_import() {
    local p
    (( allow_new_db )) && [[ ! -s $db ]] || return 0
    for p in "$base/backups/imported" "$base"/backups/.imported.partial.* "$data"/.game.db.import.*; do
        [[ ! -e $p && ! -L $p ]] || die "Found $p but no active database: an import of backups was interrupted. Refusing to start with an empty database; copy the newest backup to $db by hand or remove the leftovers, then rerun."
    done
}

# Root, late in the first provisioning (after the release and TLS, before the start). Everything is written by
# the service user: a private directory, renamed into place whole; the newest copy is linked to game.db, which
# never replaces anything. Originals (the upload, the operator's backup directory) are not changed or removed.
import_backups() {
    local imp=$base/backups/imported part=$base/backups/.imported.partial.$$ tmp=$data/.game.db.import.$$
    local i name newest_hash=
    log "Importing the backups. If this is interrupted, remove $part and $tmp if they exist and rerun; the originals are untouched."
    [[ ! -e $imp && ! -L $imp && ! -e $part && ! -L $part && ! -e $db && ! -L $db ]] ||
        die "Refusing to import: $imp or $db appeared meanwhile."
    as_user mkdir -m 0700 -- "$part" || die "Cannot create $part."
    for i in "${!import_names[@]}"; do
        name=${import_names[i]}
        as_user sh -c 'set -C; umask 077; cat > "$1"' sh "$part/$name" < "$import_dir/$name" ||
            die "Cannot copy $name; remove $part and rerun."
        [[ $(as_user sha256sum -- "$part/$name" | cut -d' ' -f1) == "${import_hashes[i]}" ]] ||
            die "The copy of $name differs from the validated file; remove $part and rerun."
        [[ $name != "$import_newest" ]] || newest_hash=${import_hashes[i]}
    done
    # The copies, as the service user sees them, must be exactly the validated set.
    as_user python3 -I -c "$IMPORT_PY" check "$part" > /dev/null || die "A copied backup failed validation; remove $part and rerun."
    # -n: an unexpected (even empty) $imp is never replaced; the partial directory must be gone afterwards.
    as_user mv -nT -- "$part" "$imp" || die "Cannot move $part to $imp."
    [[ ! -e $part && ! -L $part && -d $imp && ! -L $imp ]] ||
        die "$imp was not created from $part; nothing was overwritten. Remove $part and $imp if empty, then rerun."
    # The newest becomes the active database: copied beside it first, then linked (fails if anything is there).
    as_user sh -c 'set -C; umask 077; cat -- "$2" > "$1"' sh "$tmp" "$imp/$import_newest" ||
        die "Cannot copy the newest backup; remove $tmp and rerun."
    if [[ $(as_user sha256sum -- "$tmp" | cut -d' ' -f1) != "$newest_hash" ]]; then
        as_user rm -f -- "$tmp"
        die "The active copy differs from the validated backup; nothing was activated."
    fi
    as_user ln -T -- "$tmp" "$db" || { as_user rm -f -- "$tmp"; die "$db appeared meanwhile; it was not replaced."; }
    as_user rm -f -- "$tmp"
    verify_db || die "$db is missing after the import."
    log "Imported ${#import_names[@]} backups into $imp; $import_newest is now $db"
}

# Re-runs this script as root through interactive sudo, with the same inputs.
escalate() {
    local v e=()
    log "$1; continuing under sudo (it may ask for a password)"
    for v in PD_BASE PD_ARCHIVE PD_RELEASE PD_DOMAIN PD_EMAIL PD_PROVISION PD_RESET PD_IMPORT PREFERANS_DATA_DIR PREFERANS_SERVICE_USER; do
        [[ -z ${!v+x} ]] || e+=("$v=${!v}")
    done
    exec sudo env "${e[@]}" bash "${BASH_SOURCE[0]}" --remote
}

remote_main() {
    base=$PD_BASE domain=$PD_DOMAIN email=${PD_EMAIL:-}
    if [[ ${PD_RESET:-0} == 1 ]]; then
        [[ ${PD_PROVISION:-0} == 0 ]] || die "--reset and --provision cannot be combined."
        reset_main
        return
    fi
    archive=$PD_ARCHIVE release=$PD_RELEASE
    import_dir=${PD_IMPORT:-}
    local want_provision=${PD_PROVISION:-0}
    validate_common
    [[ $release =~ $RELEASE_RE && $archive =~ ^/[a-zA-Z0-9_./-]+$ && $want_provision =~ ^[01]$ ]] || die "Bad remote arguments."
    [[ -z $import_dir ]] || [[ $import_dir == "$(dirname -- "$archive")/import" &&
        $import_dir =~ ^/tmp/preferans-upload\.[A-Za-z0-9]{10}/import$ && $want_provision == 0 ]] ||
        die "Bad remote arguments for the backup import."
    host_checks
    routine=0
    if (( EUID != 0 )); then
        if [[ -n $import_dir ]]; then
            # The import is for the initial setup only: an installed host is refused before any sudo.
            [[ -d $base ]] && state_present && die "--backup-dir is only for the initial setup; $base is already installed."
            escalate "Importing backups needs the initial setup"
        fi
        (( ! want_provision )) || escalate "Provisioning was requested"
        [[ -d $base ]] || escalate "No install in $base yet"
        require_root_path "$base"
        state_present || escalate "No native install in $base yet"
        detect_install   # a first read of the marker; invalid state stops here
        [[ $S_INITIALIZED == 1 && $S_LAYOUT == 2 ]] || escalate "The install in $base needs the one-time setup"
        # A service added to this script since the host was set up: its unit and sudo rules need root once.
        local s
        for s in "${SERVICES[@]}"; do
            [[ -e /etc/systemd/system/preferans-$s.service ]] || escalate "preferans-$s.service is not installed yet"
        done
        take_lock
        detect_install   # again, under the lock
        [[ $S_INITIALIZED == 1 && $S_LAYOUT == 2 ]] || die "The state of $base changed while waiting for the lock."
        check_routine
        routine=1
        log "Routine update: $kind, domain $domain, data $data, user $user"
        check_provisioned
        verify_db || die "$db is missing or empty; refusing to create a new database."
        stage_release
        activate
    else
        [[ -d $base ]] || install -d -m 0755 "$base"
        require_root_path "$base"
        take_lock
        detect_install
        log "Provisioning: $kind, domain $domain, data $data, user $user"
        if [[ -n $import_dir ]]; then import_recheck; else refuse_interrupted_import; fi
        ensure_user
        ensure_layout
        ensure_packages
        if [[ $kind == fresh ]]; then ports_free || die "Ports are in use by something else."; fi
        ensure_dh
        plan_nginx
        if verify_db; then :; elif (( ! allow_new_db )); then die "$db is missing or empty; refusing to create a new database."; fi
        stage_release
        ensure_tls_and_site
        if [[ $kind == fresh ]]; then prompt_prefbuff_key; fi
        prompt_prefnotify
        if [[ -n $import_dir ]]; then import_backups; fi
        activate
        if [[ -n ${SUDO_USER:-} && $SUDO_USER != "$user" ]]; then
            log "Routine runs need the SSH user to be $user; until then every run asks for sudo."
        fi
    fi
    log "Deployed $release. Services: preferans-{server,prefbuff,prefadmin,prefnotify}; logs: journalctl -u 'preferans-*'."
    [[ -z $handoff_warning ]] || log "$handoff_warning"
    [[ -z $cache_warning ]] || log "$cache_warning"
    [[ -z $provision_warning ]] || log "$provision_warning"
}

if [[ ${BASH_SOURCE[0]} != "$0" ]]; then
    :   # sourced (for tests)
elif [[ ${1:-} == --remote ]]; then
    remote_main
else
    local_main "$@"
fi
