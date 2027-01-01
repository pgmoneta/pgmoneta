#!/bin/sh
set -eu

# Exercise local-time labels even on UTC CI runners.
TZ=${TZ:-America/New_York}
export TZ

if [ "$(id -u)" -eq 0 ]; then
   echo 'Run this test as an unprivileged user' >&2
   exit 1
fi

script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH='' cd -- "$script_dir/.." && pwd)
pg_bin=${PG_BINDIR:-$(pg_config --bindir)}
build_dir=${PGMONETA_BUILD_DIR:-"$project_dir/build/src"}
muse=${PGMONETA_MUSE:-"$build_dir/pgmoneta-muse"}
pgmoneta=${PGMONETA_BIN:-"$build_dir/pgmoneta"}
cli=${PGMONETA_CLI:-"$build_dir/pgmoneta-cli"}
admin=${PGMONETA_ADMIN:-"$build_dir/pgmoneta-admin"}
wal_g=${WAL_G:-wal-g}

for tool in "$pg_bin/initdb" "$pg_bin/pg_ctl" "$pg_bin/pg_verifybackup" "$pg_bin/psql" \
            "$muse" "$pgmoneta" "$cli" "$admin" "$wal_g" lz4 zstd python3; do
   if ! command -v "$tool" >/dev/null 2>&1 && [ ! -x "$tool" ]; then
      echo "Required test tool not found: $tool" >&2
      exit 1
   fi
done

wal_g=$(command -v "$wal_g")
# Use an isolated disposable cluster: WAL-G fixtures need their own backup lifecycle.
# Data, Unix socket and logs live here; cleanup stops source/restore servers.
temp=$(mktemp -d "${TMPDIR:-/tmp}/muse-walg.XXXXXX")
source_data="$temp/source"
source_socket="$temp/socket"
target="$temp/target"
home="$temp/home"
pg_user=${USER:-$(id -un)}
pg_password='muse-test-password'
source_port=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')
restore_port=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1]); s.close()')
pg_pid=
pgmoneta_pid=

cleanup() {
   status=$?
   for restored in "$temp"/restore-*/primary-*; do
      if [ -f "$restored/postmaster.pid" ]; then
         "$pg_bin/pg_ctl" -D "$restored" -m immediate stop >/dev/null 2>&1 || true
      fi
   done
   if [ -n "$pgmoneta_pid" ]; then
      "$cli" -c "$temp/cli.conf" shutdown >/dev/null 2>&1 || kill "$pgmoneta_pid" 2>/dev/null || true
      wait "$pgmoneta_pid" 2>/dev/null || true
   fi
   if [ -n "$pg_pid" ]; then
      "$pg_bin/pg_ctl" -D "$source_data" -m immediate stop >/dev/null 2>&1 || true
   fi
   if [ "$status" -ne 0 ]; then
      for log in "$temp"/*.log "$temp"/*.out; do
         if [ -f "$log" ]; then
            echo "=== $log ===" >&2
            tail -n 60 "$log" >&2
         fi
      done
   fi
   rm -rf "$temp"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

mkdir -p "$temp/no-walg"
cat > "$temp/no-walg/wal-g" <<'SCRIPT'
#!/bin/sh
echo 'Production migration must not execute wal-g' >&2
exit 99
SCRIPT
chmod 755 "$temp/no-walg/wal-g"

mkdir -p "$source_data" "$source_socket" "$home" "$target" "$temp/workspace" "$temp/repo-lz4"
"$pg_bin/initdb" -D "$source_data" -A trust -U "$pg_user" >/dev/null
cat >> "$source_data/postgresql.conf" <<CONFIG
archive_mode = on
archive_command = 'WALG_FILE_PREFIX=$temp/repo-lz4 WALG_COMPRESSION_METHOD=lz4 $wal_g wal-push %p'
archive_timeout = '5s'
unix_socket_directories = '$source_socket'
listen_addresses = '127.0.0.1'
port = $source_port
CONFIG
"$pg_bin/pg_ctl" -D "$source_data" -l "$temp/source.log" start >/dev/null
pg_pid=1
python3 - "$source_data" <<'PYFILES'
from pathlib import Path
import sys
for name in ['muse,comma', 'muse"quote', 'muse,combined"quote']:
    (Path(sys.argv[1]) / name).write_text('special-filename-probe')
PYFILES

export PGHOST=127.0.0.1
export PGPORT="$source_port"
export PGUSER="$pg_user"
export PGDATABASE=postgres
"$pg_bin/psql" -X -v ON_ERROR_STOP=1 -c \
   "CREATE TABLE muse_walg_probe (id integer PRIMARY KEY, value text); INSERT INTO muse_walg_probe VALUES (1, 'walg-direct-import');" \
   >/dev/null

configure_muse() {
   cat > "$temp/muse.conf" <<CONFIG
[pgmoneta]
base_dir = $target
workspace = $temp/workspace
compression = none
encryption = none
log_type = file
log_level = error
log_path = $temp/muse.log
[muse]
source_tool = wal-g
source_data_dir = $1
CONFIG
}

migrate() {
   configure_muse "$2"
   PATH="$temp/no-walg:$PATH" "$muse" -c "$temp/muse.conf" -s "$1" -b "$3"
}

wait_for_archive() {
   before=$("$pg_bin/psql" -X -Atqc 'SELECT archived_count FROM pg_stat_archiver')
   "$pg_bin/psql" -X -v ON_ERROR_STOP=1 -c 'SELECT pg_switch_wal()' >/dev/null
   "$pg_bin/psql" -X -v ON_ERROR_STOP=1 -c \
      "SELECT pg_create_restore_point('muse_walg_archive')" >/dev/null
   "$pg_bin/psql" -X -v ON_ERROR_STOP=1 -c 'SELECT pg_switch_wal()' >/dev/null
   attempt=0
   while [ "$attempt" -lt 60 ]; do
      after=$("$pg_bin/psql" -X -Atqc 'SELECT archived_count FROM pg_stat_archiver')
      if [ "$after" -gt "$before" ]; then
         return 0
      fi
      attempt=$((attempt + 1))
      sleep 1
   done
   echo 'PostgreSQL did not archive the switched WAL segment' >&2
   return 1
}

backup_name() {
   find "$1/basebackups_005" -maxdepth 1 -type f -name 'base_*_backup_stop_sentinel.json' \
      -print | sed 's|.*/||; s/_backup_stop_sentinel.json$//' | sort | tail -n 1
}

backup_label() {
   python3 - "$1/basebackups_005/$2/metadata.json" <<'PY'
import datetime
import json
import sys

with open(sys.argv[1], encoding="utf-8") as metadata_file:
    timestamp = json.load(metadata_file)["start_time"]
timestamp = datetime.datetime.fromisoformat(timestamp.replace("Z", "+00:00"))
print(timestamp.astimezone().strftime("%Y%m%d%H%M%S"))
PY
}

expect_failure() (
   server=$1
   repository=$2
   backup=$3
   : > "$temp/muse.log"
   if migrate "$server" "$repository" "$backup" >/dev/null 2>&1; then
      echo "Unexpectedly imported invalid WAL-G backup: $server" >&2
      exit 1
   fi
   test -z "$(find "$target/$server" -name '.muse-*' -print 2>/dev/null)"
   test -z "$(find "$target/$server/backup" -mindepth 1 -print 2>/dev/null)"
   if [ "$#" -eq 4 ]; then
      grep -Fq "$4" "$temp/muse.log"
   fi
)

for method in lz4 zstd; do
   repository="$temp/repo-$method"
   mkdir -p "$repository"
   "$pg_bin/psql" -X -v ON_ERROR_STOP=1 -c \
      "ALTER SYSTEM SET archive_command = 'WALG_FILE_PREFIX=$repository WALG_COMPRESSION_METHOD=$method $wal_g wal-push %p'" \
      >/dev/null
   "$pg_bin/psql" -X -v ON_ERROR_STOP=1 -c 'SELECT pg_reload_conf()' >/dev/null
   wait_for_archive
   WALG_FILE_PREFIX="$repository" WALG_COMPRESSION_METHOD="$method" \
      "$wal_g" backup-push "$source_data"

   backup=$(backup_name "$repository")
   test -n "$backup"
   label=$(backup_label "$repository" "$backup")
   configure_muse "$repository"
   PATH="$temp/no-walg:$PATH" "$muse" -c "$temp/muse.conf" -s dryrun -b "$backup" --dry-run
   test ! -e "$target/dryrun"
   migrate primary "$repository" "$backup"
   test -z "$(find "$temp/workspace" -type f -print 2>/dev/null)"
   imported="$target/primary/backup/$label/data"
   test -d "$imported"
   python3 - "$imported" <<'PYFILES'
from pathlib import Path
import csv
import json
import sys
root = Path(sys.argv[1])
paths = {entry['Path'] for entry in json.loads((root / 'backup_manifest').read_text())['Files']}
with (root.parent / 'backup.manifest').open(newline='') as stream:
    csv_paths = {row[0] for row in csv.reader(stream)}
for name in ['muse,comma', 'muse"quote', 'muse,combined"quote']:
    assert (root / name).read_text() == 'special-filename-probe'
    assert name in paths and name in csv_paths
PYFILES
   "$pg_bin/pg_verifybackup" "$imported"

   if migrate primary "$repository" "$backup" >/dev/null 2>&1; then
      echo "Duplicate import unexpectedly succeeded: $backup" >&2
      exit 1
   fi
   "$pg_bin/pg_verifybackup" "$imported"

   cp -a "$repository" "$temp/missing-$method"
   end_wal=$(python3 - "$temp/missing-$method/basebackups_005/${backup}_backup_stop_sentinel.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as sentinel_file:
    print(json.load(sentinel_file)["EndWalFileName"])
PY
)
   find "$temp/missing-$method/wal_005" -type f -name "$end_wal*" -delete
   expect_failure "missing-$method" "$temp/missing-$method" "$backup"

   cp -a "$repository" "$temp/missing-part-$method"
   first_part=$(find "$temp/missing-part-$method/basebackups_005/$backup/tar_partitions" \
      -type f -name 'part_001.tar.*' -print -quit)
   test -n "$first_part"
   rm "$first_part"
   expect_failure "missing-part-$method" "$temp/missing-part-$method" "$backup"

   cp -a "$repository" "$temp/malformed-$method"
   printf '{' > "$temp/malformed-$method/basebackups_005/$backup/metadata.json"
   expect_failure "malformed-$method" "$temp/malformed-$method" "$backup"

   cp -a "$repository" "$temp/incremental-$method"
   python3 - "$temp/incremental-$method/basebackups_005/${backup}_backup_stop_sentinel.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as sentinel_file:
    sentinel = json.load(sentinel_file)
sentinel["DeltaFrom"] = "base_000000010000000000000001"
with open(sys.argv[1], "w", encoding="utf-8") as sentinel_file:
    json.dump(sentinel, sentinel_file)
PY
   expect_failure "incremental-$method" "$temp/incremental-$method" "$backup"

   cp -a "$repository" "$temp/tablespace-$method"
   python3 - "$temp/tablespace-$method/basebackups_005/${backup}_backup_stop_sentinel.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as sentinel_file:
    sentinel = json.load(sentinel_file)
sentinel["Spec"] = {
    "base_prefix": "/tmp/source",
    "tablespaces": ["16384"],
    "16384": {"loc": "/tmp/tablespace", "link": "pg_tblspc/16384"},
}
with open(sys.argv[1], "w", encoding="utf-8") as sentinel_file:
    json.dump(sentinel, sentinel_file)
PY
   expect_failure "tablespace-$method" "$temp/tablespace-$method" "$backup"

   cp -a "$repository" "$temp/oversized-$method"
   python3 - "$temp/oversized-$method/basebackups_005/${backup}_backup_stop_sentinel.json" <<'PYTEST'
import json
import sys
from pathlib import Path

path = Path(sys.argv[1])
sentinel = json.loads(path.read_text())
sentinel["UncompressedSize"] = 1
path.write_text(json.dumps(sentinel))
PYTEST
   expect_failure "oversized-$method" "$temp/oversized-$method" "$backup" \
      'TAR import exceeds the configured size limit'

   cp -a "$repository" "$temp/wrong-version-$method"
   python3 - "$temp/wrong-version-$method/basebackups_005" "$backup" <<'PYTEST'
import json
import sys
from pathlib import Path

base = Path(sys.argv[1])
backup = sys.argv[2]
sentinel_path = base / f"{backup}_backup_stop_sentinel.json"
metadata_path = base / backup / "metadata.json"
sentinel = json.loads(sentinel_path.read_text())
metadata = json.loads(metadata_path.read_text())
wrong_version = 160000 if sentinel["PgVersion"] // 10000 == 15 else 150000
sentinel["PgVersion"] = metadata["pg_version"] = wrong_version
sentinel_path.write_text(json.dumps(sentinel))
metadata_path.write_text(json.dumps(metadata))
PYTEST
   expect_failure "wrong-version-$method" "$temp/wrong-version-$method" "$backup" \
      'WAL-G PG_VERSION does not match sentinel PostgreSQL version'

   cp -a "$repository" "$temp/invalid-control-$method"
   control_tar=$(find "$temp/invalid-control-$method/basebackups_005/$backup/tar_partitions" \
      -type f -name 'pg_control.tar.*' -print -quit)
   "$method" -d -c "$control_tar" > "$temp/control.tar"
   python3 - "$temp/control.tar" <<'PYTEST'
import sys
import tarfile
from pathlib import Path

path = Path(sys.argv[1])
with tarfile.open(path) as archive:
    member, = [m for m in archive if m.isfile() and m.name.endswith("/pg_control")]
with path.open("r+b") as data:
    data.seek(member.offset_data)
    data.write(bytes(member.size))
PYTEST
   "$method" -q -c "$temp/control.tar" > "$control_tar"
   expect_failure "invalid-control-$method" "$temp/invalid-control-$method" "$backup" \
      'Invalid WAL-G pg_control'

   if [ "$method" = lz4 ]; then
      cp -a "$repository" "$temp/encrypted"
      control_tar=$(find "$temp/encrypted/basebackups_005/$backup/tar_partitions" \
         -type f -name 'pg_control.tar.lz4' -print -quit)
      printf 'encrypted source archive' > "$control_tar"
      expect_failure encrypted "$temp/encrypted" "$backup"

      cp -a "$repository" "$temp/traversal"
      control_tar=$(find "$temp/traversal/basebackups_005/$backup/tar_partitions" \
         -type f -name 'pg_control.tar.lz4' -print -quit)
      test -n "$control_tar"
      python3 - "$temp/malicious.tar" <<'PY'
import io
import sys
import tarfile

with tarfile.open(sys.argv[1], "w", format=tarfile.USTAR_FORMAT) as archive:
    # The path stays within the fixture even if the guard regresses.
    member = tarfile.TarInfo("global/../muse-walg-probe")
    member.size = 1
    archive.addfile(member, io.BytesIO(b"x"))
PY
      lz4 -q -c "$temp/malicious.tar" > "$control_tar"
      expect_failure traversal "$temp/traversal" "$backup" "Failed to extract entry:"

      cp -a "$repository" "$temp/symlink"
      control_tar=$(find "$temp/symlink/basebackups_005/$backup/tar_partitions" \
         -type f -name 'pg_control.tar.lz4' -print -quit)
      python3 - "$temp/malicious.tar" symlink <<'PY'
import io
import sys
import tarfile

with tarfile.open(sys.argv[1], "w", format=tarfile.USTAR_FORMAT) as archive:
    member = tarfile.TarInfo("pg_control")
    member.type = tarfile.SYMTYPE
    member.linkname = "../../../../../escape-dir"
    archive.addfile(member)
    payload = b"should not escape"
    member = tarfile.TarInfo("pg_control/escaped")
    member.size = len(payload)
    archive.addfile(member, io.BytesIO(payload))
PY
      lz4 -q -c "$temp/malicious.tar" > "$control_tar"
      expect_failure symlink "$temp/symlink" "$backup"
      test ! -e "$temp/escape-dir/escaped"
   fi

   sleep 1
done

cat > "$temp/pgmoneta.conf" <<CONFIG
[pgmoneta]
host = localhost
base_dir = $target
workspace = $temp/workspace
unix_socket_dir = $temp/socket
metrics = 0
compression = none
encryption = none
log_type = file
log_level = debug
log_path = $temp/pgmoneta.log
[primary]
host = 127.0.0.1
port = $source_port
user = $pg_user
wal_slot = muse_walg
workers = 2
CONFIG
cat > "$temp/cli.conf" <<CONFIG
unix_socket_dir = $temp/socket
log_type = file
log_level = error
log_path = $temp/cli.log
CONFIG
HOME="$home" "$admin" master-key -P "$pg_password" >/dev/null
HOME="$home" "$admin" -f "$temp/users.conf" -U "$pg_user" -P "$pg_password" user add >/dev/null
HOME="$home" python3 -c 'import os, sys; os.setsid(); os.execv(sys.argv[1], sys.argv[1:])' \
   "$pgmoneta" -c "$temp/pgmoneta.conf" -u "$temp/users.conf" >"$temp/pgmoneta.out" 2>&1 &
pgmoneta_pid=$!
attempt=0
while [ "$attempt" -lt 60 ]; do
   if "$cli" -c "$temp/cli.conf" status >/dev/null 2>&1; then
      break
   fi
   attempt=$((attempt + 1))
   sleep 1
done
if [ "$attempt" -eq 60 ]; then
   cat "$temp/pgmoneta.out" >&2
   echo 'pgmoneta did not start for restore testing' >&2
   exit 1
fi

for repository in "$temp/repo-lz4" "$temp/repo-zstd"; do
   backup=$(backup_name "$repository")
   label=$(backup_label "$repository" "$backup")
   restore="$temp/restore-$label"
   "$cli" -c "$temp/cli.conf" restore primary "$label" "$restore"
   restored="$restore/primary-$label"
   "$pg_bin/pg_ctl" -D "$restored" -l "$temp/restore.log" \
      -o "-h 127.0.0.1 -p $restore_port" start >/dev/null
   result=$(PGPORT=$restore_port "$pg_bin/psql" -X -Atqc \
      'SELECT value FROM muse_walg_probe WHERE id = 1')
   test "$result" = walg-direct-import
   "$pg_bin/pg_ctl" -D "$restored" -m fast stop >/dev/null

   relation=$("$pg_bin/psql" -X -Atqc "SELECT pg_relation_filepath('muse_walg_probe')")
   test -n "$relation"
   printf 'corruption probe' >> "$target/primary/backup/$label/data/$relation"
   if "$cli" -c "$temp/cli.conf" restore primary "$label" "$temp/damaged-$label"; then
      echo "Restore accepted a corrupted imported backup: $label" >&2
      exit 1
   fi
   grep -F "$relation: Hash mismatch" "$temp/pgmoneta.log"
done

echo 'WAL-G lz4/zstd migration, restore, startup, row verification, and negative cases passed'
