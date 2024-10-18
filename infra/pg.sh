#!/usr/bin/env bash
# Run two local PostgreSQL 16 clusters on Unix sockets. Each gets its own random SCRAM passwords.
#   pg.sh start STATE_DIR | load STATE_DIR DATASET_DIR DBNAME | stop STATE_DIR
# Keep STATE_DIR between runs. Stopping a server leaves the data in place.
# Skip the load if the manifest hash matches. Only this script uses admin.pgpass.
# The coordinator reads STATE_DIR/reader.pgpass.
set -euo pipefail
umask 077
cd "$(dirname "$0")/.."
bin=${PG_BIN:-$(dirname "$(command -v pg_ctl)")}
cmd=${1:?start, load or stop}; dir=$(realpath -m "${2:?state directory}")
secret() { head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n'; }
psql_as() { local s=$1 user=$2; shift 2; PGPASSFILE=$dir/admin.pgpass "$bin/psql" -XqAt -v ON_ERROR_STOP=1 -h "$dir/$s" -U "$user" "$@"; }

init_one() {
  local s=$1 admin loader reader
  mkdir "$dir/$s"
  admin=$(secret); loader=$(secret); reader=$(secret)
  "$bin/initdb" -D "$dir/data$s" -U postgres -A scram-sha-256 --pwfile=<(echo "$admin") \
    -E UTF8 --locale=C --no-sync >/dev/null
  cat >> "$dir/data$s/postgresql.conf" <<CONF
listen_addresses = ''
unix_socket_directories = '$dir/$s'
unix_socket_permissions = 0700
max_connections = 30
shared_buffers = 256MB
work_mem = 32MB
maintenance_work_mem = 128MB
fsync = off
full_page_writes = off
synchronous_commit = off
max_wal_size = 256MB
autovacuum = off
jit = off
max_parallel_workers_per_gather = 0
timezone = 'UTC'
CONF
  printf '%s:*:*:%s:%s\n' "$dir/$s" postgres "$admin" "$dir/$s" "loader_$s" "$loader" > "$dir/admin$s"
  printf '%s:*:*:%s:%s\n' "$dir/$s" "reader_$s" "$reader" > "$dir/reader$s"
  "$bin/pg_ctl" -D "$dir/data$s" -l "$dir/log$s" -w start >/dev/null
  PGPASSFILE=$dir/admin$s "$bin/psql" -Xq -v ON_ERROR_STOP=1 -h "$dir/$s" -U postgres -d postgres <<SQL
CREATE ROLE loader_$s LOGIN PASSWORD '$loader';
CREATE ROLE reader_$s LOGIN PASSWORD '$reader' NOSUPERUSER NOCREATEDB NOCREATEROLE NOINHERIT;
ALTER ROLE reader_$s SET default_transaction_read_only = on;
SQL
}

start() {
  if [ -f "$dir/ready" ]; then
    local s
    for s in 0 1; do
      "$bin/pg_ctl" -D "$dir/data$s" status >/dev/null || "$bin/pg_ctl" -D "$dir/data$s" -l "$dir/log$s" -w start >/dev/null
    done
    return
  fi
  if [ -d "$dir" ] && [ -n "$(ls -A "$dir")" ]; then
    echo "$dir is not empty and not a finished state directory; remove it by hand or choose another" >&2; exit 1
  fi
  mkdir -p "$dir"
  init_one 0 & local p0=$!
  init_one 1 & local p1=$!
  wait "$p0"; wait "$p1"
  cat "$dir/admin0" "$dir/admin1" > "$dir/admin.pgpass"
  cat "$dir/reader0" "$dir/reader1" > "$dir/reader.pgpass"
  touch "$dir/ready"
}

load_one() {
  local s=$1 data=$2 db=$3 want sha have=""
  want=$(sed -n "s/^sha256_source$s=//p" "$data/manifest")
  echo "$want  $data/source$s.csv" | sha256sum -c --status || { echo "checksum mismatch: $data/source$s.csv" >&2; exit 1; }
  sha=$(sha256sum "$data/manifest" | cut -d' ' -f1)
  if [ -n "$(psql_as "$s" postgres -d postgres -c "SELECT 1 FROM pg_database WHERE datname = '$db'")" ]; then
    have=$(psql_as "$s" postgres -d "$db" -c "SELECT manifest_sha256 FROM dataset_meta" 2>/dev/null) || have=""
    [ "$have" != "$sha" ] || return 0
    psql_as "$s" postgres -d postgres -c "DROP DATABASE $db"
  fi
  psql_as "$s" postgres -d postgres -c "CREATE DATABASE $db OWNER loader_$s" \
    -c "REVOKE ALL ON DATABASE $db FROM PUBLIC" -c "GRANT CONNECT ON DATABASE $db TO reader_$s"
  psql_as "$s" postgres -d "$db" -c "ALTER SCHEMA public OWNER TO loader_$s"
  psql_as "$s" "loader_$s" -d "$db" -v source_id="$s" -v reader="reader_$s" -v manifest_sha="$sha" \
    -f infra/schema.sql < "$data/source$s.csv"
}

load() {
  local data=${1:?dataset directory} db=${2:?database name}
  [[ $db =~ ^[a-z][a-z0-9_]{0,40}$ ]] || { echo "bad database name: $db" >&2; exit 1; }
  load_one 0 "$data" "$db" & local p0=$!
  load_one 1 "$data" "$db" & local p1=$!
  wait "$p0"; wait "$p1"
}

stop() {
  local s
  for s in 0 1; do
    if [ -f "$dir/data$s/postmaster.pid" ]; then "$bin/pg_ctl" -D "$dir/data$s" -m fast -w stop >/dev/null; fi
  done
}

case $cmd in
  start) start ;;
  load) load "${3:-}" "${4:-}" ;;
  stop) stop ;;
  *) echo "unknown command: $cmd" >&2; exit 1 ;;
esac
