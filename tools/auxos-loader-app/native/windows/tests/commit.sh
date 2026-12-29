#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Host regression test for physical-partition write commit semantics.
set -euo pipefail
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

cat > "$work/fake-wintool" <<'EOF'
#!/bin/bash
set -u
trap 'echo KILLED > "$FAKE_MARK_DIR/killed"; exit 99' TERM INT

cmd="${1:-}"
sub="${2:-}"
echo "$*" >> "$FAKE_MARK_DIR/invocations"

# Read-only commands
case "$cmd:$sub" in
    image:info)
        echo '{"windows_version":"11","arch":"arm64"}'
        exit 0
        ;;
    image:drivers|verify:*|disk:list-partitions)
        if [ "${FAKE_SLOW_READ:-0}" = "1" ]; then
            echo $$ > "$FAKE_MARK_DIR/read_started"
            sleep 10 &
            wait $!
            exit 0
        fi
        echo '{"ok":true}'
        exit 0
        ;;
    bcd:enum)
        echo '{"objects":[]}'
        exit 0
        ;;
    disk:inspect)
        if [ "${FAKE_SLOW_READ:-0}" = "1" ]; then
            echo $$ > "$FAKE_MARK_DIR/read_started"
            sleep 10 &
            wait $!
            exit 0
        fi
        echo '{"table":"gpt","windows":{"partition":2},"partitions":[{"index":2,"fs":"ntfs","role":"windows","hibernated":true,"journal_open":false}]}'
        exit 0
        ;;
esac

# Mutating commands: target image is argument 3.
target="${3:-}"
if [ -z "$target" ]; then
    echo "missing target" >&2
    exit 1
fi
printf 'PARTIAL\n' > "$target"
echo $$ > "$FAKE_MARK_DIR/write_started"
sleep "${FAKE_WRITE_SLEEP:-0.6}" &
wait $!
printf 'COMPLETE\n' > "$target"
echo '{"ok":true}'
exit 0
EOF
chmod +x "$work/fake-wintool"

mkdir -p "$work/data" "$work/marks"
export FAKE_MARK_DIR="$work/marks"

cc -std=c11 -O1 -Wall -Wextra -c ../common/process.c -I.. -I../host -o "$work/process.o"
srcs=(
    commit_test.cpp
    ../pkg/windows_operation.cpp
    ../pkg/windows_driver_archive.cpp
    ../pkg/winvdisks.cpp
    ../services/context.cpp
    ../services/events.cpp
    ../services/saf_export.cpp
    ../services/tasks.cpp
    ../services/uup_cache.cpp
    ../store/disk_file_leases.cpp
    ../common/host_path_mapper.cpp
    ../common/identity.cpp
    ../common/wire.cpp
    ../host/configuration.cpp
    ../host/disk_write_guard.cpp
    ../host/in_use.cpp
    ../host/mounted_files.cpp
    ../host/paths.cpp
    ../host/vhdx_summary.cpp
    ../jsoncpp/src/json_reader.cpp
    ../jsoncpp/src/json_value.cpp
    ../jsoncpp/src/json_writer.cpp
)
objs=("$work/process.o")
pids=()
i=0
for s in "${srcs[@]}"; do
    obj="$work/o_$i.o"
    objs+=("$obj")
    g++ -std=c++20 -O1 -Wall -Wextra -pthread -I.. -I../host -I../jsoncpp/include -c "$s" -o "$obj" &
    pids+=($!)
    i=$((i + 1))
done
for p in "${pids[@]}"; do
    wait "$p"
done
g++ -pthread "${objs[@]}" -lz -o "$work/commit_test"

"$work/commit_test" "$work/data" "$work/fake-wintool" "$work/marks" "$work/target.img"
