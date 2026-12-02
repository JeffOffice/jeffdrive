#!/bin/sh
# Starts a real S3-compatible server in docker on this computer, makes a
# bucket, runs the conformance program (drivebucket) against it, and removes
# the container and its data at the end, even when something fails.
#
# Usage: tools/bucket-test.sh <garage|minio> [drivebucket options]
#        tools/bucket-test.sh <garage|minio> --app-test <path to jeffdriveapptests>
#   --app-test runs the app's own Test This Bucket checks (BucketCheckLiveTests) against the server instead of drivebucket.
#        tools/bucket-test.sh hosted <env file>
#   Options go to drivebucket (--speed, --limit-check: see tests/drivebucket.cpp); with --speed the
#   server's in-memory disk is 12 GB instead of 3, and the data and the server stay in memory.
#   garage  dxflrs/garage (the Garage project's own image), container jd-test-garage
#   minio   container jd-test-minio from MinIO's current edition (AIStor), pinned below to the image's
#           digest; JD_MINIO_IMAGE names another local image. It needs a license file (a free one exists
#           for one computer): JD_MINIO_LICENSE, default $HOME/minio/minio.license, mounted read-only
#           and never printed. docs/services.md has the story. Without the image or the license the
#           run prints one line and exits 3, "not run".
#   hosted  no docker: a bucket on a hosted service. The env file (never printed, read only inside a
#           subshell) has JD_ACCESS_KEY_ID, JD_SECRET_ACCESS_KEY, JD_ENDPOINT, JD_BUCKET, and optionally
#           JD_REGION (default auto) and JD_PATH_STYLE=0. The conformance run and then --test go under one
#           fresh prefix, jeffdrive-test-<UTC time>-<16 hex>/, which is removed at the end even when
#           something failed (--clean also aborts unfinished part uploads). Output has any 32-hex
#           account id masked. After them the way-out check (drivexport against a small encrypted drive, about
#           0.4 MB) runs under a second prefix of its own, jeffdrive-test-export-<12 hex>/, also removed. Moves under 300 MB; never --speed against a hosted service without leave.
# The server listens on 127.0.0.1 only, on an unusual port. The access key and
# secret are made fresh for each run, passed to the container through the
# environment, and never written into the repository or printed. Exit code 0:
# every check passed.
root=$(cd "$(dirname "$0")/.." && pwd)
svc=$1
shift
disk=3g
for a in "$@"; do [ "$a" = --speed ] && disk=12g; done
case "$svc" in
    garage) name=jd-test-garage; port=29190 ;;
    minio)  name=jd-test-minio;  port=29191 ;;
    hosted) name=""; port="" ;;
    *) echo "usage: tools/bucket-test.sh <garage|minio|hosted <env file>>"; exit 2 ;;
esac
work=$(mktemp -d "${TMPDIR:-/tmp}/jd-bucket-XXXXXX") || exit 2
chmod 700 "$work"
cleanup() {
    [ -n "$name" ] && docker rm -f -v "$name" >/dev/null 2>&1
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT TERM
cap=""
if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=16G"; fi
hex() { od -An -N"$1" -tx1 /dev/urandom | tr -d ' \n'; }

# 1. the conformance program, built once and kept
bin="$root/build/bucket-bin"
launcher=""
if command -v ccache >/dev/null 2>&1; then launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"; fi
if ! cmake -S "$root" -B "$bin" -G Ninja -DCMAKE_BUILD_TYPE=Release $launcher >"$work/build.log" 2>&1 ||
   ! $cap ninja -C "$bin" -j8 drivebucket drivexport >>"$work/build.log" 2>&1; then
    tail -n 20 "$work/build.log"
    echo "bucket-test: BUILD FAILED"
    exit 1
fi

# The way out: publish a small encrypted drive, export it with the built drivexport (the passphrase on standard input), and compare the
# exported folder with the source, then once more as of now and once as of before the drive existed. It needs only the JD_S3_* settings
# of the run (endpoint, region, bucket, keys, scratch folder, path style), and its own prefix, which it removes at the end even when a
# step failed. It runs in a subshell, so the prefix it sets never leaks into what follows. Prints its summary line; exit 0: it matched.
export_check() {
    (
        src="$work/export-src"; pw="$work/export-pass"
        mkdir -p "$src/docs/deeper" "$src/empty folder"
        head -c 300000 /dev/urandom >"$src/random.bin"
        head -c 70000 /dev/urandom >"$src/docs/deeper/more.bin"
        printf 'hello\n' >"$src/hello.txt"
        : >"$src/zero-length.dat"
        hex 16 >"$pw"; chmod 600 "$pw"
        export JD_S3_PREFIX="jeffdrive-test-export-$(hex 6)"
        ok=1
        $cap timeout -k 10 300 "$bin/drivebucket" --publish-drive "$src" --passphrase-file "$pw" || ok=0
        if [ $ok = 1 ]; then
            $cap timeout -k 10 300 "$bin/drivexport" "$work/export-out" <"$pw" >"$work/export.out" || ok=0
            tail -n 1 "$work/export.out"
            diff -r -x .jd-export "$src" "$work/export-out" >"$work/export.diff" 2>&1 || ok=0
            # An --as-of moment is cut to the whole second, and the publish's last batch is stamped inside the second it ended in:
            # a moment taken in that same second falls before that batch and rightly leaves its files out (drivexport refuses a
            # moment in the future, so a second cannot be added). Wait until the clock is a whole second past the publish.
            sleep 1.1
            $cap timeout -k 10 300 "$bin/drivexport" --as-of "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$work/export-now" <"$pw" >/dev/null || ok=0
            diff -r -x .jd-export "$src" "$work/export-now" >>"$work/export.diff" 2>&1 || ok=0
            $cap timeout -k 10 300 "$bin/drivexport" --as-of 2020-01-01 "$work/export-then" <"$pw" >/dev/null || ok=0
            [ "$(find "$work/export-then" -type f ! -name .jd-export | wc -l)" = 0 ] || ok=0
            [ "$(find "$work/export-out" -type f ! -name .jd-export | wc -l)" = 4 ] || ok=0
        fi
        "$bin/drivebucket" --clean >/dev/null 2>&1 || ok=0
        if [ $ok = 1 ]; then echo "bucket-test: drivexport matches the source (byte for byte, and --as-of)"; exit 0; fi
        head -n 10 "$work/export.diff" 2>/dev/null
        echo "bucket-test: drivexport DIFFERS from the source"
        exit 1
    )
}

# 1b. a hosted service: the same program, a fresh prefix, no docker
if [ "$svc" = hosted ]; then
    envfile=$1
    if [ $# -ne 1 ] || [ ! -r "$envfile" ]; then echo "usage: tools/bucket-test.sh hosted <env file>"; exit 2; fi
    prefix="jeffdrive-test-$(date -u +%Y%m%dT%H%M%SZ)-$(hex 8)"
    mkdir -p "$work/tmp"
    start=$(date +%s)
    mask() { sed -u -E 's/[0-9a-f]{32}/<account>/g'; }
    {
        (
            set -a; . "$envfile"; set +a
            export JD_S3_ENDPOINT=$JD_ENDPOINT JD_S3_REGION=${JD_REGION:-auto} JD_S3_BUCKET=$JD_BUCKET \
                   JD_S3_ACCESS_KEY=$JD_ACCESS_KEY_ID JD_S3_SECRET_KEY=$JD_SECRET_ACCESS_KEY JD_S3_TMP="$work/tmp" \
                   JD_S3_PREFIX=$prefix JD_S3_PATH_STYLE=${JD_PATH_STYLE:-1}
            echo "bucket-test: hosted prefix $prefix/"
            $cap timeout -k 10 5400 "$bin/drivebucket"
            code=$?
            if [ $code -eq 0 ]; then
                if [ "$JD_S3_PATH_STYLE" = 0 ]; then vh=--virtual-host; else vh=; fi
                $cap timeout -k 10 180 "$bin/drivebucket" --test "$JD_S3_ENDPOINT" "$JD_S3_REGION" "$JD_S3_BUCKET" $vh
                code=$?
                echo "bucket-test: drivebucket --test exit $code"
            fi
            if [ $code -eq 0 ]; then export_check || code=1; fi
            "$bin/drivebucket" --clean; cl=$?
            [ $cl -eq 0 ] || code=1
            echo "bucket-test: hosted exit $code"
            echo $code >"$work/code"
        ) 2>&1
    } | mask
    code=$(cat "$work/code" 2>/dev/null); [ -n "$code" ] || code=1
    echo "bucket-test: hosted exit $code in $(( $(date +%s) - start )) s, load $(cut -d' ' -f1-3 /proc/loadavg)"
    exit $code
fi

# 2. the server
docker rm -f -v "$name" >/dev/null 2>&1   # only a leftover of ours, by name
region=us-east-1
bucket=jd-test
case "$svc" in
garage)
    image=dxflrs/garage:v2.6.0
    region=garage
    cat >"$work/garage.toml" <<TOML
metadata_dir = "/var/lib/garage/meta"
data_dir = "/var/lib/garage/data"
db_engine = "sqlite"
replication_factor = 1
rpc_bind_addr = "127.0.0.1:3901"
rpc_public_addr = "127.0.0.1:3901"
[s3_api]
s3_region = "garage"
api_bind_addr = "[::]:3900"
[admin]
api_bind_addr = "127.0.0.1:3903"
TOML
    export GARAGE_RPC_SECRET=$(hex 32) GARAGE_ADMIN_TOKEN=$(hex 24) GARAGE_METRICS_TOKEN=$(hex 24)
    docker run -d --name "$name" -p 127.0.0.1:$port:3900 --tmpfs /var/lib/garage:rw,size=$disk \
        -v "$work/garage.toml:/etc/garage.toml:ro" \
        -e GARAGE_RPC_SECRET -e GARAGE_ADMIN_TOKEN -e GARAGE_METRICS_TOKEN "$image" >/dev/null || { echo "bucket-test: cannot start $image"; exit 1; }
    unset GARAGE_RPC_SECRET GARAGE_ADMIN_TOKEN GARAGE_METRICS_TOKEN
    g() { docker exec "$name" /garage "$@"; }
    i=0
    until g status >/dev/null 2>&1; do
        i=$((i + 1)); [ $i -gt 60 ] && { echo "bucket-test: garage did not start"; docker logs "$name" 2>&1 | tail -5; exit 1; }
        sleep 1
    done
    node=$(g node id -q 2>/dev/null | cut -d@ -f1)
    g layout assign -z dc1 -c 4G "$node" >/dev/null 2>&1 &&
    g layout apply --version 1 >/dev/null 2>&1 || { echo "bucket-test: garage layout failed"; exit 1; }
    g bucket create $bucket >/dev/null 2>&1 || { echo "bucket-test: cannot create the bucket"; exit 1; }
    g key create jd-test >"$work/key.txt" 2>&1 || { echo "bucket-test: cannot create the key"; exit 1; }
    access=$(sed -n 's/^Key ID: *//p' "$work/key.txt" | head -n 1)
    secret=$(sed -n 's/^Secret key: *//p' "$work/key.txt" | head -n 1)
    rm -f "$work/key.txt"
    g bucket allow --read --write --owner $bucket --key jd-test >/dev/null 2>&1 || { echo "bucket-test: cannot grant the key"; exit 1; }
    ;;
minio)
    image=${JD_MINIO_IMAGE:-quay.io/minio/aistor/minio@sha256:107cf2014a9583c74c11e3cdbd6903d89c2244355886b89ce532f4ecae9c23f3}
    license=${JD_MINIO_LICENSE:-$HOME/minio/minio.license}
    if ! docker image inspect "$image" >/dev/null 2>&1; then
        echo "bucket-test: minio not run, image $image is not on this computer; pull it, or set JD_MINIO_IMAGE to another local image."
        exit 3
    fi
    if [ ! -f "$license" ]; then
        echo "bucket-test: minio not run, no license file at $license; get MinIO's free license and set JD_MINIO_LICENSE to its path."
        exit 3
    fi
    mkdir -p "$work/minio-data"
    access=$(hex 8); secret=$(hex 16)
    export MINIO_ROOT_USER=$access MINIO_ROOT_PASSWORD=$secret
    docker run -d --name "$name" -p 127.0.0.1:$port:9000 --user "$(id -u):$(id -g)" \
        -v "$work/minio-data:/mnt/data" -v "$license:/minio.license:ro" \
        -e MINIO_ROOT_USER -e MINIO_ROOT_PASSWORD "$image" minio server /mnt/data --license /minio.license >/dev/null || { echo "bucket-test: cannot start $image"; exit 1; }
    unset MINIO_ROOT_USER MINIO_ROOT_PASSWORD
    ;;
esac

# 3. wait for the S3 port, make the bucket where the server did not, run the program
i=0
until curl -s -o /dev/null --max-time 2 "http://127.0.0.1:$port/"; do
    i=$((i + 1)); [ $i -gt 60 ] && { echo "bucket-test: $svc does not answer on 127.0.0.1:$port"; exit 1; }
    sleep 1
done
export JD_S3_ENDPOINT="http://127.0.0.1:$port" JD_S3_REGION=$region JD_S3_BUCKET=$bucket \
       JD_S3_ACCESS_KEY=$access JD_S3_SECRET_KEY=$secret JD_S3_TMP="$work/tmp"
mkdir -p "$work/tmp"
if [ "$svc" = minio ]; then
    # MinIO makes a bucket through the S3 call for it, which S3Store has no use for: curl signs one.
    # The keys go to curl in a private file, not on its command line.
    printf 'user = "%s:%s"\n' "$access" "$secret" >"$work/curlrc"
    # It answers before it is ready ("Server not initialized yet"), so try for up to 30 seconds.
    i=0
    until curl -s -o /dev/null -f --max-time 20 -K "$work/curlrc" --aws-sigv4 "aws:amz:$region:s3" -X PUT \
        "http://127.0.0.1:$port/$bucket"; do
        i=$((i + 1)); [ $i -gt 30 ] && { echo "bucket-test: cannot create the bucket"; exit 1; }
        sleep 1
    done
    rm -f "$work/curlrc"
fi
start=$(date +%s)
if [ "$1" = --app-test ]; then
    # The exit code of the test program itself, not of the pipe: a file carries it out.
    {
        JD_TEST_ONLY=BucketCheckLiveTests QT_QPA_PLATFORM=offscreen $cap timeout -k 10 600 "$2" 2>&1
        echo $? >"$work/code"
    } | head -c 20000000 | grep -E "^(PASS|FAIL|Totals|SKIP)|Loc:|Actual|Expected"
    code=$(cat "$work/code" 2>/dev/null); [ -n "$code" ] || code=1
    echo "bucket-test: $svc app test exit $code in $(( $(date +%s) - start )) s"
    exit $code
fi
$cap timeout -k 10 1500 "$bin/drivebucket" "$@"
code=$?
if [ $# -eq 0 ] && [ $code -eq 0 ]; then
    # the command-line front end of Test This Bucket, as it will be run against the hosted services
    JD_ACCESS_KEY_ID=$access JD_SECRET_ACCESS_KEY=$secret $cap timeout -k 10 120 "$bin/drivebucket" --test "$JD_S3_ENDPOINT" "$region" "$bucket"
    code=$?
    echo "bucket-test: drivebucket --test exit $code"
fi
if [ $# -eq 0 ] && [ $code -eq 0 ]; then
    export_check || code=1
fi
echo "bucket-test: $svc exit $code in $(( $(date +%s) - start )) s"
exit $code
