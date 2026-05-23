#!/bin/bash
#
# rocksdb_bench.sh — RocksDB db_bench against the HFSSS simulator via NBD.
#
# Starts the HFSSS NBD server + QEMU guest, prepares a filesystem on the
# exported NVMe block device, installs RocksDB tools, and runs db_bench
# workloads. Collects simulator-side GC/WAF/latency metrics in parallel
# and produces a unified benchmark report.
#
# Usage:
#   ./scripts/rocksdb_bench.sh [options]
#
# Options:
#   --size-mb N          Device size in MiB (default: 2048)
#   --mode MODE          NBD mode: sync, mt, async (default: mt)
#   --workloads LIST     Comma-separated workload list (default: all)
#                        Options: fillseq,fillrandom,readrandom,readwhilewriting,
#                                 overwrite,deleterandom,readseq
#   --duration-s N       Duration per benchmark step in seconds (default: 60)
#   --artifacts-dir DIR  Output directory for reports and logs
#   --keep-env           Keep QEMU/NBD running after completion
#   --skip-build         Skip rebuilding hfsss-nbd-server
#   --help               Show this help
#
# Example:
#   ./scripts/rocksdb_bench.sh --size-mb 4096 --workloads fillrandom,overwrite
#
# Prerequisites:
#   - QEMU guest image (guest/alpine-hfsss.qcow2)
#   - The guest must have a working C++17 toolchain for RocksDB compilation,
#     or a pre-installed db_bench binary at /usr/local/bin/db_bench

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
HFSSS_BLACKBOX_ENV="$SCRIPT_DIR/qemu_blackbox/lib/env.sh"
if [ ! -f "$HFSSS_BLACKBOX_ENV" ]; then
    echo "FATAL: missing HFSSS black-box environment library: $HFSSS_BLACKBOX_ENV" >&2
    exit 1
fi
# shellcheck source=qemu_blackbox/lib/env.sh
. "$HFSSS_BLACKBOX_ENV"

for fn in \
    hfsss_blackbox_init_defaults \
    hfsss_blackbox_prepare_dirs \
    hfsss_blackbox_start_env \
    hfsss_blackbox_wait_for_guest_ready \
    hfsss_blackbox_cleanup \
    hfsss_guest_run \
    hfsss_guest_capture \
    hfsss_die \
    hfsss_warn
do
    if ! declare -f "$fn" >/dev/null 2>&1; then
        echo "FATAL: required HFSSS black-box helper not found: $fn" >&2
        exit 1
    fi
done

usage() {
    sed -n '2,28p' "$0"
    exit 0
}

hfsss_blackbox_init_defaults

# Override defaults for RocksDB benchmark
HFSSS_NBD_SIZE_MB="${HFSSS_NBD_SIZE_MB:-2048}"
DURATION_S=60
SELECTED_WORKLOADS=""
declare -a WORKLOADS=()
ARTIFACTS_DIR=""
KEEP_ENV=0
SKIP_BUILD=0

while [ $# -gt 0 ]; do
    case "$1" in
        --size-mb)
            [ $# -ge 2 ] || hfsss_die "--size-mb requires a value"
            HFSSS_NBD_SIZE_MB="$2"
            shift 2
            ;;
        --mode)
            [ $# -ge 2 ] || hfsss_die "--mode requires a value"
            HFSSS_NBD_MODE="$2"
            shift 2
            ;;
        --workloads)
            [ $# -ge 2 ] || hfsss_die "--workloads requires a value"
            SELECTED_WORKLOADS="$2"
            shift 2
            ;;
        --duration-s)
            [ $# -ge 2 ] || hfsss_die "--duration-s requires a value"
            DURATION_S="$2"
            shift 2
            ;;
        --artifacts-dir)
            [ $# -ge 2 ] || hfsss_die "--artifacts-dir requires a value"
            ARTIFACTS_DIR="$2"
            HFSSS_ARTIFACT_ROOT="$ARTIFACTS_DIR"
            HFSSS_NBD_LOG="$HFSSS_ARTIFACT_ROOT/nbd-server.log"
            HFSSS_QEMU_CONSOLE_LOG="$HFSSS_ARTIFACT_ROOT/qemu-console.log"
            shift 2
            ;;
        --keep-env)
            KEEP_ENV=1
            HFSSS_KEEP_ENV=1
            shift
            ;;
        --skip-build)
            SKIP_BUILD=1
            HFSSS_BUILD_NBD=0
            shift
            ;;
        --help|-h)
            usage
            ;;
        *)
            hfsss_die "unknown option: $1"
            ;;
    esac
done

# Workload definitions
ALL_WORKLOADS=(
    "fillseq:--benchmarks=fillseq --num=1000000 --value_size=4096 --compression_type=none"
    "fillrandom:--benchmarks=fillrandom --num=500000 --value_size=4096 --compression_type=none"
    "overwrite:--benchmarks=overwrite --num=500000 --value_size=4096 --compression_type=none --use_existing_db=1"
    "readrandom:--benchmarks=readrandom --num=100000 --reads=500000 --use_existing_db=1"
    "readwhilewriting:--benchmarks=readwhilewriting --num=100000 --reads=300000 --duration=$DURATION_S --use_existing_db=1"
    "deleterandom:--benchmarks=deleterandom --num=100000 --use_existing_db=1"
    "readseq:--benchmarks=readseq --num=50000 --reads=500000 --use_existing_db=1"
)

if [ -n "$SELECTED_WORKLOADS" ]; then
    IFS=',' read -ra NAMES <<<"$SELECTED_WORKLOADS"
    for name in "${NAMES[@]}"; do
        name="$(echo "$name" | xargs)"
        found=0
        for def in "${ALL_WORKLOADS[@]}"; do
            wl_name="${def%%:*}"
            if [ "$wl_name" = "$name" ]; then
                WORKLOADS+=("$def")
                found=1
                break
            fi
        done
        [ "$found" -eq 1 ] || hfsss_warn "unknown workload: $name (skipping)"
    done
else
    WORKLOADS=("${ALL_WORKLOADS[@]}")
fi

[ "${#WORKLOADS[@]}" -gt 0 ] || hfsss_die "no valid workloads selected"

# Default artifacts directory
if [ -z "$ARTIFACTS_DIR" ]; then
    HFSSS_ARTIFACT_ROOT="$SCRIPT_DIR/../build/rocksdb-bench/$(hfsss_timestamp)"
fi

# ---------------------------------------------------------------
# Helper: run a command on the guest, capturing output
# ---------------------------------------------------------------
guest_sh() {
    hfsss_guest_run "$1"
}

guest_has_cmd() {
    guest_sh "command -v $1 >/dev/null 2>&1" && return 0 || return 1
}

# ---------------------------------------------------------------
# Ensure RocksDB db_bench is available in the guest
# ---------------------------------------------------------------
ensure_rocksdb() {
    echo "[rocksdb] checking for db_bench in guest..."

    if guest_has_cmd db_bench; then
        local ver
        ver="$(guest_sh "db_bench --version 2>&1 || true")"
        echo "[rocksdb] db_bench found: $ver"
        return 0
    fi

    echo "[rocksdb] db_bench not found, attempting install..."

    # Try Alpine package
    if guest_sh "apk info rocksdb 2>/dev/null | grep -q rocksdb"; then
        echo "[rocksdb] installing rocksdb via apk..."
        guest_sh "apk add --no-cache rocksdb rocksdb-dev" || true
        if guest_has_cmd db_bench; then
            echo "[rocksdb] installed via apk"
            return 0
        fi
    fi

    # Try to build from source (lightweight: only db_bench, static link)
    echo "[rocksdb] building db_bench from source (this may take a while)..."
    guest_sh 'cat > /tmp/build_db_bench.sh << "SCRIPTEOF"
#!/bin/sh
set -e
# Install build deps if missing
apk add --no-cache git build-base cmake ninja gflags-dev snappy-dev \
    zlib-dev bzip2-dev lz4-dev zstd-dev curl-dev >/dev/null 2>&1 || true

BUILD_DIR=/tmp/rocksdb-build
rm -rf "$BUILD_DIR"
git clone --depth 1 --branch v9.9.3 \
    https://github.com/facebook/rocksdb.git "$BUILD_DIR" 2>/dev/null || {
    # If git fails (no network), try tarball
    echo "git clone failed, trying tarball..."
    curl -sL https://github.com/facebook/rocksdb/archive/refs/tags/v9.9.3.tar.gz \
        | tar xz -C /tmp
    mv /tmp/rocksdb-9.9.3 "$BUILD_DIR"
}

mkdir -p "$BUILD_DIR/build"
cd "$BUILD_DIR/build"
cmake .. -DCMAKE_BUILD_TYPE=Release \
    -DWITH_TESTS=OFF -DWITH_TOOLS=ON -DWITH_GFLAGS=ON \
    -DROCKSDB_BUILD_SHARED=OFF -DWITH_SNAPPY=ON -DWITH_LZ4=ON \
    -DWITH_ZSTD=ON -DFAIL_ON_WARNINGS=OFF \
    -GNinja >/dev/null 2>&1
ninja db_bench >/dev/null 2>&1
cp db_bench /usr/local/bin/db_bench
chmod +x /usr/local/bin/db_bench
rm -rf "$BUILD_DIR"
SCRIPTEOF'
    guest_sh "sh /tmp/build_db_bench.sh" || {
        hfsss_warn "RocksDB build failed. Falling back to fio-based RocksDB I/O pattern emulation."
        return 1
    }

    if guest_has_cmd db_bench; then
        echo "[rocksdb] db_bench built and installed successfully"
        return 0
    fi
    return 1
}

# ---------------------------------------------------------------
# Run fio-based RocksDB I/O pattern emulation as fallback
# ---------------------------------------------------------------
run_fio_rocksdb_emulation() {
    echo "[rocksdb] running fio-based RocksDB I/O pattern emulation..."

    guest_sh "apk add --no-cache fio >/dev/null 2>&1 || true"

    local mount_point="/mnt/rocksdb"
    guest_sh "mkdir -p $mount_point"

    # Format NVMe device if needed
    guest_sh "blkid $HFSSS_GUEST_NVME_DEV || mkfs.ext4 -F $HFSSS_GUEST_NVME_DEV" >/dev/null 2>&1
    guest_sh "mount $HFSSS_GUEST_NVME_DEV $mount_point" >/dev/null 2>&1

    local results_dir="$mount_point/bench_results"
    guest_sh "mkdir -p $results_dir"

    # RocksDB I/O patterns (extracted from db_bench source):
    # - fillseq: sequential writes, 4KB blocks (SST file writes)
    # - fillrandom: random writes, 4KB blocks, fsync every 1MB
    # - readrandom: random reads, 4KB blocks
    # - readwhilewriting: 1 reader thread + 1 writer thread
    # - overwrite: random writes to existing keys
    # - compact: large sequential reads + writes (compaction)

    local fio_jobs=(
        "fillseq:rw=write:bs=4k:iodepth=1:rate_iops=50000"
        "fillrandom:rw=randwrite:bs=4k:iodepth=32:fsync=256"
        "readrandom:rw=randread:bs=4k:iodepth=32"
        "readwhilewriting:rw=randrw:rwmixread=70:bs=4k:iodepth=32"
        "overwrite:rw=randwrite:bs=4k:iodepth=64:fsync=256"
        "compact:rw=rw:rwmixread=50:bs=1M:iodepth=8"
    )

    for wl_def in "${WORKLOADS[@]}"; do
        wl_name="${wl_def%%:*}"
        echo "  --- fio/$wl_name ---"

        # Find matching fio parameters
        local fio_params=""
        for fj in "${fio_jobs[@]}"; do
            if [ "${fj%%:*}" = "$wl_name" ]; then
                fio_params="${fj#*:}"
                break
            fi
        done
        [ -n "$fio_params" ] || continue

        local bench_file="$results_dir/bench_${wl_name}"
        local job_name="hfsss_rocksdb_${wl_name}"

        # Write fio job config
        guest_sh "cat > /tmp/fio_${wl_name}.job << 'EOF'
[global]
name=$job_name
filename=$bench_file
size=512M
time_based=1
runtime=$DURATION_S
direct=1
ioengine=libaio
group_reporting=1
numjobs=1

[${wl_name}]
$(echo "$fio_params" | tr ':' '\n' | sed 's/,/\n/g')
EOF"

        guest_sh "fio /tmp/fio_${wl_name}.job --output=/tmp/fio_${wl_name}.json --output-format=json" || true

        # Fetch results from guest
        local local_dir="$HFSSS_ARTIFACT_ROOT/$wl_name"
        mkdir -p "$local_dir"
        hfsss_guest_capture "$local_dir/fio.json" "$local_dir/fio.stderr.log" \
            "cat /tmp/fio_${wl_name}.json" || true
    done

    guest_sh "umount $mount_point || true"
}

# ---------------------------------------------------------------
# Run actual db_bench
# ---------------------------------------------------------------
run_db_bench() {
    echo "[rocksdb] running db_bench benchmarks..."

    local mount_point="/mnt/rocksdb"
    guest_sh "mkdir -p $mount_point"

    # Format and mount
    echo "[rocksdb] preparing filesystem on $HFSSS_GUEST_NVME_DEV..."
    guest_sh "blkid $HFSSS_GUEST_NVME_DEV 2>/dev/null && wipefs -a $HFSSS_GUEST_NVME_DEV || true" >/dev/null 2>&1
    guest_sh "mkfs.ext4 -F $HFSSS_GUEST_NVME_DEV" >/dev/null 2>&1
    guest_sh "mount -o noatime $HFSSS_GUEST_NVME_DEV $mount_point"

    local db_dir="$mount_point/rocksdb_data"
    guest_sh "mkdir -p $db_dir"
    guest_sh "mkdir -p /tmp/rocksdb_results"

    local total_workloads="${#WORKLOADS[@]}"
    local idx=0

    for wl_def in "${WORKLOADS[@]}"; do
        idx=$((idx + 1))
        local wl_name="${wl_def%%:*}"
        local wl_args="${wl_def#*:}"

        echo ""
        echo "============================================"
        echo "[rocksdb] [$idx/$total_workloads] Running: $wl_name"
        echo "[rocksdb] Args: $wl_args"
        echo "============================================"

        local result_file="/tmp/rocksdb_results/${wl_name}.log"
        local cmd="db_bench --db=$db_dir $wl_args --stats_interval_seconds=5 \
            --stats_per_interval=1 --report_interval_seconds=10 \
            --report_file=/tmp/rocksdb_results/${wl_name}_report.csv 2>&1 | tee $result_file"

        guest_sh "$cmd" || {
            echo "[rocksdb] WARNING: $wl_name exited with code $?"
        }

        # For non-destructive workloads, preserve the DB
        case "$wl_name" in
            fillseq|fillrandom)
                echo "[rocksdb] clearing DB for next phase..."
                guest_sh "rm -rf $db_dir && mkdir -p $db_dir"
                ;;
            *) ;;
        esac

        # Fetch results
        local local_dir="$HFSSS_ARTIFACT_ROOT/$wl_name"
        mkdir -p "$local_dir"
        hfsss_guest_capture "$local_dir/db_bench.log" "$local_dir/db_bench.stderr.log" \
            "cat $result_file" || true
        hfsss_guest_capture "$local_dir/db_bench_report.csv" "$local_dir/csv.stderr.log" \
            "cat /tmp/rocksdb_results/${wl_name}_report.csv 2>/dev/null || true" || true

        echo "[rocksdb] $wl_name complete, artifacts in $local_dir"
    done

    guest_sh "umount $mount_point || true"
}

# ---------------------------------------------------------------
# Collect simulator-side GC/WAF stats via NBD server log
# ---------------------------------------------------------------
collect_simulator_stats() {
    local out_dir="$1"
    mkdir -p "$out_dir"

    # Extract GC-related entries from NBD server log
    if [ -f "$HFSSS_NBD_LOG" ]; then
        grep -E 'gc=|waf=|moved=|free_blk=' "$HFSSS_NBD_LOG" >"$out_dir/sim_gc.log" 2>/dev/null || true
        grep -E 'latency|p99|nospc|corrupt' "$HFSSS_NBD_LOG" >"$out_dir/sim_events.log" 2>/dev/null || true
        cp "$HFSSS_NBD_LOG" "$out_dir/nbd-server-full.log" 2>/dev/null || true
    fi

    # Guest-side NVMe SMART log
    if guest_has_cmd nvme 2>/dev/null; then
        hfsss_guest_capture "$out_dir/nvme-smart.log" "$out_dir/nvme-smart.stderr.log" \
            "nvme smart-log $HFSSS_GUEST_NVME_CTRL" || true
    fi

    # Guest dmesg for any NVMe errors
    hfsss_guest_capture "$out_dir/guest-dmesg.log" "$out_dir/dmesg.stderr.log" \
        "dmesg | grep -E 'nvme|I/O error|blk_update'" || true
}

# ---------------------------------------------------------------
# Generate summary report
# ---------------------------------------------------------------
generate_report() {
    local report="$HFSSS_ARTIFACT_ROOT/rocksdb_bench_report.txt"

    cat >"$report" <<EOF
============================================
HFSSS RocksDB Benchmark Report
============================================
Date:       $(date)
NBD mode:   $HFSSS_NBD_MODE
Device size: ${HFSSS_NBD_SIZE_MB}MB
Duration per workload: ${DURATION_S}s
Workloads:  ${WORKLOADS[*]}
Artifacts:  $HFSSS_ARTIFACT_ROOT
Simulator GC log: $HFSSS_ARTIFACT_ROOT/sim_gc.log
--------------------------------------------

EOF

    for wl_def in "${WORKLOADS[@]}"; do
        local wl_name="${wl_def%%:*}"
        local wl_dir="$HFSSS_ARTIFACT_ROOT/$wl_name"

        {
            printf "## %s\n" "$wl_name"
            if [ -f "$wl_dir/db_bench.log" ]; then
                # Extract key metrics from db_bench output
                grep -E 'micros/op|ops/sec|MB/sec|Cumulative writes|Cumulative stalls' \
                    "$wl_dir/db_bench.log" | tail -5 || echo "  (no metrics extracted)"
            elif [ -f "$wl_dir/fio.json" ]; then
                printf "  (fio emulation — see %s/fio.json)\n" "$wl_dir"
            fi
            printf "\n"
        } >>"$report"
    done

    {
        printf "## Simulator GC Summary\n"
        if [ -f "$HFSSS_ARTIFACT_ROOT/sim_gc.log" ]; then
            local gc_lines
            gc_lines="$(wc -l <"$HFSSS_ARTIFACT_ROOT/sim_gc.log")"
            printf "  GC event lines captured: %s\n" "$gc_lines"
            printf "  (see %s for full log)\n" "$HFSSS_ARTIFACT_ROOT/sim_gc.log"
        else
            printf "  (no GC events captured)\n"
        fi
    } >>"$report"

    printf "\nReport written to: %s\n" "$report"
}

# ---------------------------------------------------------------
# Main
# ---------------------------------------------------------------
main() {
    echo "============================================"
    echo "HFSSS RocksDB Benchmark"
    echo "============================================"
    echo "Device size: ${HFSSS_NBD_SIZE_MB}MB"
    echo "NBD mode:    $HFSSS_NBD_MODE"
    echo "Duration:    ${DURATION_S}s per workload"
    echo "Workloads:   $(echo "${WORKLOADS[@]}" | tr ' ' '\n' | sed 's/:.*//' | tr '\n' ' ')"
    echo "Artifacts:   $HFSSS_ARTIFACT_ROOT"
    echo "============================================"
    echo ""

    # Prepare environment
    hfsss_blackbox_prepare_dirs
    trap hfsss_blackbox_cleanup EXIT

    if [ "$SKIP_BUILD" != "1" ]; then
        HFSSS_BUILD_NBD=1
    fi

    echo "[setup] starting simulator + QEMU environment..."
    hfsss_blackbox_start_env
    hfsss_blackbox_wait_for_guest_ready "$HFSSS_QEMU_PID" 90

    # Determine RocksDB availability
    ROCKSDB_AVAILABLE=0
    if ensure_rocksdb; then
        ROCKSDB_AVAILABLE=1
        run_db_bench
    else
        run_fio_rocksdb_emulation
    fi

    # Collect results
    echo ""
    echo "[collect] gathering simulator and guest statistics..."
    collect_simulator_stats "$HFSSS_ARTIFACT_ROOT"
    generate_report

    echo ""
    echo "============================================"
    echo "[done] RocksDB benchmark complete."
    echo "Artifacts: $HFSSS_ARTIFACT_ROOT"
    echo "============================================"
}

main
